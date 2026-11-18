# dagu 基础驱动计划（living document）

> 版本 v0.1 · 2026-11-18 · 本文档随进度修改；每节末尾的「进度」行是权威状态。
> 证据分级：✅ 已在本机代码/FDT/日志里核对；⚠️ 来自设备记录或二手资料，未亲手核对；❓未知。
> 详细取证见 `docs/research/`（GPU 已有完整报告）。

## 0. 总览

| # | 驱动 | 现状 | 关键依赖 | 参考实现 | 量级 | 风险 | 优先级 |
|---|---|---|---|---|---|---|---|
| ① | 显示 + 背光 | 只有固件 GOP 帧缓冲（`dagu-video-physical.patch`），无 IOKit 显示服务 | GopFramebuffer ABI 绑定、扫描内存、KTZ8866 I2C | sheng：`GopFramebuffer` + `AppleARMBacklight`（同款 KTZ8866） | S–M（天级） | 中：ABI 绑定/扫描内存保留 | **1** |
| ② | 触控 | 无 | GENI I2C、Himax 协议、IOHIDDevice | `ShengHidInput`（Novatek，改成 Himax） | S（天级） | 中：Himax 固件/协议资料 | **2** |
| ③ | GPU（A650） | 无（`CONFIG_XNU_NATIVE_ADRENO` 未开） | ZAP/SQE/GMU 固件、SMMU、bank0 映射 | `A650Gmu` kit（pipa 已写）+ `FFT-infra/Adreno650`（alioth 实机到桌面） | M–L（1–3 周） | **高**：ZAP 签名、bank0 不可映射 | **3** |
| ④ | Metal | 无 | ③ + Turnip/插件/GPU addon | `AdrenoMetal`（`os_abi` 已含 21H461） | M（天级，依赖③） | 中 | 4 |
| ⑤ | 音频 | 无 | CS35L41/WSA881x、GENI I2C/SoundWire、ADSP | 无现成组件 | ? | 高：iOS 音频栈与 Qualcomm 拓扑不匹配 | 5 |
| ⑥ | 视频编解码 | 无（SpringBoard/mediaserverd 疑似因此 SIGTRAP） | Venus ≠ Apple H9；只能打桩或软件回退 | 无 | ? | 高：不可真正驱动 | 6 |
| ⑦ | NPU | 无 | ANE ≠ Hexagon | 无 | — | 极高：短期不可行 | 7 |

## 1. 依赖关系

```
固件 GOP 帧缓冲 ──> ①显示(GopFramebuffer, CPU 拷贝) ──> ②触控(输入事件可投递)
                              │
                              └─> ④Metal(fb-gpu=1 GPU 拷贝上屏)
                                       ▲
③GPU内核(A650: GMU→CP→BO/fence) ───────┘
      │
      └─ 共享：SMMU(ArmSmmu4K)、reserved memory、RPMH/AOP 电源

⑤音频：独立（GENI I2C/SoundWire + CS35L41/WSA881x + 可能的 ADSP）
⑥视频：依赖 ③/④（解码出帧要有 IOSurface/Metal 呈现），但硬件不同源 → 先"不崩"
⑦NPU：独立，且当前无可行路径
```

## 2. GPU（Adreno 650）—— 最短路径已存在

### 2.1 iOS 侧需要什么
Metal → `AdrenoMetal`(metal2vulkan) → Turnip(freedreno) → **Darwin KMD**（内核 GPU 用户客户端 ABI）→ `Adreno740` 类驱动 → GPU。内核侧要发布 `IOAccelerator`/`NativeAdreno` 服务与 `DeviceInfo`（GMEM/UBWC/bank bit），用户侧由 `NativeAdrenoMetal.bundle` + `libvulkan_freedreno.dylib` 承担。
出处：`UniXNU/docs/porting/gpu.md`（运行路径、构建命令、`gpu-addon=1`、`TU_DEBUG=gmem,nocb`）。

### 2.2 现有资产（✅ 已核对）
- **`refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650Gmu*`**（2121 行，含主机测试）：A650 GMU 冷启动 8 阶段、RSC/PDC、固件分块装载+回读、boot 寄存器、HFI start（perf/带宽表）、GX 上电、CX/时钟/命令库寄存器序列、region 表裁剪。**不含**：GPU 核（非 GMU）初始化、SQE、ZAP、CP、ring、中断、SMMU context 编程、resume/DCVS；`A650GmuIo/Services` 全是函数指针，**没有任何实现**。
- **`UniXNU/drivers/Adreno740`**（76 文件）：A7xx 专属 13 项（`NativeAdrenoA740HwInit.h`、`Pwrup*`、`CpInit`、`Irq`、`Ring`、`Preempt`、`Gmu*`、`PerfCounters`），家族通用 16 项（ABI/Client/UserClient/Publish/Vm/Memory/Pool/Cpu/Smmu*/HandleIndex/Status/Sha256/Time/Timer/Trace/Firmware/Accelerator/Board）。
- **`FFT-infra/Adreno650`**（⚠️ 设备记录）：Adreno740 的 A650 设备分支，alioth（同 SM8250-AC + A650）实机到「桌面出现 + 已知图正确」，把 A6xx/A7XX 差异量化为 **4 文件 11 个分支点**（中断掩码 `0x03d0e242`、`CP_RB_CNTL.NO_UPDATE`、6 word submit 前导、`CACHE_FLUSH_TS` 作 fence、8 dword `CP_ME_INIT` 等）。出处 `UniXNU/docs/.vitepress/device-records/alioth.toml:303-380`。
- **`unixnu-adreno6xx`**（⚠️）：A6xx 另一实现，含 **ZAP via SCM**、板级资源层 `NativeAdrenoA6xxResources`（窗口/中断/SMMU bank/SID）——"板级资源层"的好样板。

### 2.3 dagu 硬件事实（✅ `inputs/stock.fdt`，解析脚本 `UniXNU-dagu/scripts/parse_fdt.py`）
| 块 | 地址/大小 |
|---|---|
| kgsl-3d0 | `0x3d00000+0x40000`、`0x3d61000+0x800`(cx_dbgc)、`0x3de0000+0x10000`(rscc)、`0x3d8b000+0x2000`(isense)、`0x6900000+0x80000`(qdss)；IRQ SPI **300** |
| GMU | `0x3d6a000+0x30000`、pdc_cfg `0xb290000+0x10000`、pdc_seq `0xb490000+0x10000`；IRQ 304/305 |
| GPUCC / GCC-GPU | `0x3d90000+0x9000`；`0x171000`(cfg_ahb)、`0x152000`(vote) |
| GPU SMMU | `0x3da0000+0x10000` + tcu `0x3dc2000+0x20`；QSMMUv500；TBU `0x3dc5000`(stream 0x000–0x3ff)、`0x3dc9000`(0x400–0x7ff) |
| chip id / UBWC | `qcom,chipid=0x06050002`、`highest-bank-bit=0x10`、`ubwc-mode=4`、`min-access-length=0x20` |

- **SMMU SID 已解**（qcom 两 cell `<base mask>`，mask 每个置位是一个可变地址位）：GPU context = `<0 0x401>` → SID **0,1,0x400,0x401**（与 alioth 实测 routes=4 吻合）；GMU kernel CB = `<5 0x400>` → **5,0x405**。
- **OPP 七档** 305/400/441.6/490/525/587/670 MHz ↔ RPMh level 64/128/144/192/224/256/320，与 `A650GmuBuildStartup` 硬编码表**逐项相同** ✅。
- **speed-bin 陷阱**：`qcom,gpu-pwrlevels-0` 顶档只有 **587 MHz**（bin1–4 才 670）；不要无条件用 perf 7。
- **dagu 头号结构性问题**：XNU 只拥有 **bank1**（`0xC0000000+7GiB`），而 PIL/ZAP `0x8681a000`、cmd-db `0x80860000`、splash `0x9c000000` 全在 **bank0**（`dts/dagu.dts:8-13`）。alioth/pipa 都拥有 bank0，所以没人踩过。

### 2.4 要改什么（文件级）
1. **新增板级 glue**（`UniXNU-dagu/package/`，参照 pipa 的 `GpuProbe.cpp` 形态）：`DaguGpuWindows.cpp`（窗口 read32/write32/barrier + 时钟/电源寄存器访问）、`DaguGpuPower.cpp`（调用 `A650GmuPower*` 的 mode 2/3/6 序列 + CX/GDSC + GPLL0 投票）、`DaguGmuBoot.cpp`（4 个 GMU 区域分配/SMMU 映射/固件注入/调用 `A650GmuColdStart`）、`DaguGpuInit.cpp`（SQE 装载、`a6xx_hw_init`、CP init、IRQ 接线）。
2. **驱动侧**：走 `feeds.toml` 覆盖 `Adreno740` 到 A650 分支（或设备补丁形式加 `NativeAdrenoA650*`），核心是 §2.2 那 11 个分支点 + `DeviceInfo`（UBWC/GMEM/bank bit）+ kernel BO VA 上移（A650 GMEM 从 0 开始，`0..0x120000` 被 UCHE GMEM 占用）。
3. **配置**：`board.toml` `[components] include` 加 `Adreno740`/`AdrenoMetal`；`[kernel] archives` 加 `component:Adreno740` 与 glue 脚本；`configs/dagu_defconfig` 开 `CONFIG_XNU_NATIVE_ADRENO=y`；payload 加 `--gpu-addon` 与 `gpu-addon=1`。
4. **固件**：`a650_gmu.bin`(≈41548 B)、`a650_sqe.fw`(≈31632 B)、`a650_zap`（vendor `.mdt` 需按程序头重排成 ≈13964 B）。实体进 `.cache/firmware/`，`proprietary-files.txt` 记录，构建脚本按 `bytes+sha256` pin。
5. **显示联动**：P6 需要 ①。

### 2.5 分阶段与判据
| 阶段 | 目标 | 判据 |
|---|---|---|
| P0 | 只读盘点（窗口可读、SMMU/电源现状、speed_bin） | 读到 `RBBM_STATUS`/SMMU `ID0/ID1/ID2`/`CM3_SYSRESET`，与 §2.3 一致 |
| P1 | CX + 时钟（mode 2→3→6） | GDSCR `PWR_ON`、`gmu_clk_src`=200 MHz、5 branch CLK_OFF=0 |
| P2 | GMU 冷启动 + HFI | `A650GmuResult.phase=8`、`reset_verified=1`、`firmware_ready/hfi_ready=1`、firmware version 合理 |
| P3 | GPU context + CP + marker | `routes 4`、marker 读回一致、`rptr==wptr`、`CP_HW_FAULT=0` |
| P4 | 一次 IB + fence | fence 前进、无 timeout |
| P5 | 已知图 + Metal 设备 | `METAL ok`；Turnip 冒烟图四色正确 |
| P6 | 上屏 swap | 先 CPU 拷贝（①的路），再 `fb-gpu=1` |

### 2.6 风险
1. **ZAP**：拿不到或重排后 TZ 拒绝 → 永远出不了 secure 模式，0 帧且无软件兜底。
2. **bank0 映射**：ZAP/cmd-db/splash 都在 bank0；需要一次最小探针回答"非 owned DRAM 能否映射"，否则要补 bank0 excluded-ranges 支持或改 ZAP 加载方式（BO+SCM 传 PA）。
3. speed-bin：bin0 顶频 587 MHz。
4. `a650_sqe.fw` 是否去掉首 dword（A740 注释是唯一线索）。

**进度**：`[ ] P0 [ ] P1 [ ] P2 [ ] P3 [ ] P4 [ ] P5 [ ] P6`

## 3. 显示 + 背光（优先级 1）

- **现状**：UEFI 已点亮面板（菜单可见），GOP 帧缓冲 `0x9C000000`、1600×2560、stride 6400 B；XNU 只用 `dagu-video-physical.patch` 映射它做 kprintf 控制台；无 IOKit 显示服务。
- **iOS 需要**：`MobileFramebuffer`/`IOSurface` 服务（`GopFramebuffer` 的 `NativeLegacyDisplay.cpp`/`NativeGOPPresenter.cpp`/`NativeGOPWire.h`），`CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y` + `offline-legacy-*` 绑定参数；swap 与 vsync；背光服务（`AppleARMBacklight` metaclass 回答 + `IODisplayParameters.brightness`）。
- **参考实现**：sheng（`scripts/build-gop-legacy-display.py`、`package/AppleARMBacklight.cpp`、`DisplayTimingProbe.cpp`）；dagu 背光控制器与 sheng **同款 KTZ8866** ✅（stock FDT）。
- **要改什么**：新增 `scripts/build-gop-legacy-display-dagu.py`（照 sheng 改 ABI 绑定/候选内核）；`board.toml` 加 `GopFramebuffer` 组件 + `[kernel] archives` 的 late archive；defconfig 开 `CONFIG_XNU_NATIVE_LEGACY_DISPLAY`；`package/AppleARMBacklight.cpp` 改成 dagu 的 I2C 引擎/地址/亮度编码；kernel_args 加 `vsync=<Hz>`、`backlight=1`；DTS 暴露帧缓冲/背光节点。
- **判据**：日志出现显示发布与 swap 完成计数；屏上能从固件菜单切到 XNU 呈现的一帧；背光 min/mid/max 可读回。
- **风险**：扫描内存（splash 区）在 bank0；ABI 绑定要按候选内核 audit；没有 DPU 驱动时 vsync 只能先固定频率。

**进度**：`[ ] 组件接入 [ ] CPU 拷贝上屏 [ ] vsync [ ] 背光`

## 4. 触控（优先级 2）

- **硬件**：**Himax**（stock FDT：`xiaomi-touch`、`himax,touch-game-param-config*`、`touch_vddio_vreg`）✅；走 GENI I2C。
- **参考实现**：`UniXNU/drivers/ShengHidInput`（`NativeHidInput.cpp`，把触摸事件变成 `IOHIDDevice` 上报）+ `ShengNovatekTouch`（I2C 触摸的骨架）；`QcomGeniSpi`/GENI I2C 组件。
- **要改什么**：新增 `ShengHidInput` 的设备分支或 `DaguHimaxTouch`：GENI I2C 传输 + Himax 初始化/中断 + HID 上报；`board.toml` 组件/archives；defconfig；DTS 加 I2C 节点（pinctrl、中断、电源）。
- **判据**：`IOHIDDevice` 出现、触点坐标事件可读、屏幕上的点击被 SpringBoard 识别（依赖显示与 UI 起来）。
- **风险**：Himax 具体型号/固件、I2C 地址待确认；坐标矩阵/旋转。

**进度**：`[ ] I2C 通道 [ ] Himax 初始化 [ ] HID 上报 [ ] 校准`

## 5. 音频（优先级 5，调研中）

- **硬件**：CS35L41 智能功放（14 处节点）+ WSA881x（8 处）✅；是否有 WCD938x codec / SoundWire / ADSP 待确认。
- **难点**：iOS 音频栈（AppleEmbeddedAudio/AppleHDA 一系）与 Qualcomm 的拓扑完全不同；需要判断"最小可用路由"与"只能打桩"的边界。
- **状态**：调研智能体正在补（`plans/research/media-audio-video-npu.md`）。

**进度**：`[ ] 调研 [ ] 方案定稿 [ ] 实施`

## 6. 视频编解码（优先级 6，调研中）

- **事实**：iOS 的硬件 codec 是 Apple 的（H9 等），dagu 是 Qualcomm Venus —— **无法直接驱动**。
- **短期目标**：让 VideoToolbox 优雅降级而不是 `brk`（SpringBoard/mediaserverd 的 SIGTRAP 疑似源于此，需用暂存的 trap 探针进一步确认 pc）。
- **状态**：调研中。

**进度**：`[ ] 调研 [ ] 打桩方案 [ ] 验证不崩`

## 7. NPU（优先级 7，调研中）

- **事实**：iOS 用 ANE（`AppleNeuralEngine`/H11ANE 系），dagu 是 Hexagon（fastrpc/CDSP）—— 没有可行的短路径。
- **状态**：调研中；预期结论为"长期不可行/需自研桥接"。

**进度**：`[ ] 调研 [ ] 结论`

## 8. 总体进度

| 阶段 | 内容 | 状态 |
|---|---|---|
| 0 | 基线：无探针的干净镜像 | ☑ `boot-clean1-20261118.img`（kernel `3cf7598a`，boot `22c86b35`） |
| 1 | 显示 CPU 拷贝上屏 + 背光 | ☐ |
| 2 | 触控 HID 上报 | ☐ |
| 3 | GPU P0–P2（窗口/电源/GMU/HFI） | ☐ |
| 4 | GPU P3–P4（CP/ring/fence） | ☐ |
| 5 | Metal 设备 + 已知图 | ☐ |
| 6 | GPU 拷贝上屏 | ☐ |
| 7 | 音频最小路由 | ☐ |
| 8 | 视频不崩（打桩） | ☐ |
| 9 | NPU 结论 | ☐ |

## 9. 证据与参考

- 官方文档：`UniXNU/docs/porting/{display,input,gpu,gpu-diagnostics,power,drivers,platform}.md`；在线 `unixnu.com/porting/{display,input,gpu}`
- 组件条目：`UniXNU/components.toml`（`Adreno740` / `AdrenoMetal` / `AdrenoFirmware`(A6xx/A7xx HFI) / `AdrenoPM4` / `ArmSmmu4K` / `GopFramebuffer` / `ShengHidInput` / `ShengNovatekTouch` / `QcomGeniSpi`）
- 参考实现：`refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650Gmu*`；`UniXNU/drivers/{Adreno740,AdrenoMetal,GopFramebuffer}`；设备记录 `UniXNU/docs/.vitepress/device-records/{alioth,sirius-huajifruit,pipa}*.toml`
- dagu 硬件：`inputs/stock.fdt`（解析 `UniXNU-dagu/scripts/parse_fdt.py`）、内核日志 `initialize_screen`
- 调研报告：`docs/research/gpu-a650.md`（363 行，逐条出处）

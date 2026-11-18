# dagu 基础驱动计划（living document）

> 版本 v0.1 · 2026-11-18 · 本文档随进度修改；每节末尾的「进度」行是权威状态。
> 证据分级：✅ 已在本机代码/FDT/日志里核对；⚠️ 来自设备记录或二手资料，未亲手核对；❓未知。
> 详细取证见 `docs/research/`（GPU 已有完整报告）。

## 0. 总览

| # | 驱动 | 现状 | 关键依赖 | 参考实现 | 量级 | 风险 | 优先级 |
|---|---|---|---|---|---|---|---|
| ① | 显示 + 背光 | 只有固件 GOP 帧缓冲，无 IOKit 显示服务 | 190 槽 ABI、扫描内存、KTZ8866×2 @0x11 或 PM8150L WLED | sheng `build-gop-legacy-display.py` + `AppleARMBacklight`（同款芯片） | S–M（天级） | 中：bank0 扫描内存、背光主控二选一 | **1** |
| ② | 触控 | 无 | GENI I2C（UniXNU 没有，需移植 sheng `GeniI2c.h`）、Himax 协议、IOHIDDevice | `ShengHidInput`（通用层可复用）+ Novatek 骨架 | S–M（天级） | 中：Himax 型号/地址/固件未知 | **2** |
| ③ | GPU（A650） | 无（`CONFIG_XNU_NATIVE_ADRENO` 未开） | ZAP/SQE/GMU 固件、SMMU、bank0 映射 | `A650Gmu` kit（pipa 已写）+ `FFT-infra/Adreno650`（alioth 实机到桌面） | M–L（1–3 周） | **高**：ZAP 签名、bank0 不可映射 | **3** |
| ④ | Metal | 无 | ③ + Turnip/插件/GPU addon | `AdrenoMetal`（`os_abi` 已含 21H461） | M（天级，依赖③） | 中 | 4 |
| ⑤ | 音频 | 无 | CS35L41/WSA881x、GENI I2C/SoundWire、ADSP | 无现成组件 | ? | 高：iOS 音频栈与 Qualcomm 拓扑不匹配 | 5 |
| ⑥ | 视频编解码 | 无 | Venus ≠ Apple H9；走软件解/打桩 | 无 | ? | 高：不可真正驱动 | 6 |
| ⑦ | NPU | 本 OS 镜像无 ANE kext ⇒ 不阻塞 | — | — | — | 无（若将来要 CoreML 加速另立课题） | 不做 |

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

## 3. 显示 + 背光（优先级 1，调研完成）

- **现状**：UEFI 已点亮面板（菜单可见），GOP 帧缓冲 `0x9C000000`、1600×2560、stride 6400 B；XNU 只用 `dagu-video-physical.patch` 映射它做 kprintf 控制台；无 IOKit 显示服务。
- **iOS 侧 ✅**：`GopFramebuffer` 三件套 —— `NativeLegacyDisplay.cpp`（`IOMobileFramebufferLegacy`，190 槽 ABI，**必须槽位全占满**，缺一个就 `unclassifiedNNN()` panic）、`NativeGOPPresenter.cpp`（帧所有权 + `NGPPresent/NGPSwap/NGPComplete`，CPU `transfer()` 与 GPU `gpu_offer()` 两条路）、`NativeGOPWire.h`（唯一线上 ABI，格式 BGRX8888 / RGBA16F_LINEAR / RGBA16F_ENCODED，全有 static_assert 尺寸锁）。只接受真 IOSurface 且只 1 层（多层要走 IOSurfaceAccelerator，本机没有）。
- **构建**：`components.toml` 里 `GopFramebuffer` 的 `build = []`（没有现成脚本），但 `UniXNU/scripts/` 已有整套校验器（`audit-mobile-graphics-legacy.py`、`check-native-legacy-display.py`、`check-offline-legacy-swap.py`、`check-gop-handoff-checkpoints.py` 等）。sheng 的 `build-gop-legacy-display.py` 做的是"对 prelinked candidate 做 ABI 资格校验 → 产出 late archive + 背光服务"，**需从 GitHub 取一份作参照（唯一外部依赖）**。
- **dagu 要改**：
  - 新增 `scripts/build-gop-legacy-display-dagu.py`：候选内核换成本仓 `kernel.macho`（每次内核重建都要重跑 audit），GOP 几何用 `0x9C000000`/1600×2560/stride 6400/BGRA8888，背光换成 KTZ8866 双控制器。
  - `board.toml`：`[components] include += "GopFramebuffer"`；`[kernel] archives += "build-gop-legacy-display-dagu.py"`；`kernel_args += "vsync=60"`、`"backlight=1"`、调试期 `"log-display=1"`。
  - `configs/dagu_defconfig`：`CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`（`kernel.py:18` 会把 `CONFIG_XNU_*` 变成 `XNU_*` 环境变量；`build-xnu-4k-baseline.sh:377,382` 消费它并带 stamp 触发 `IOUserClient.cpo` 重编）。
  - `dts/dagu.dts`：**先不加节点**，GOP 几何走驱动常量（同 UFS 的教训）。
- **背光（✅ 硬件确认）**：**KTZ8866 ×2 @ I2C `0x11`**（`ktz8866@11`、`Pktz,ktz8866a/b`、`ktz8866,hwen-gpio`）+ **PM8150L SPMI WLED**（`qcom,pm8150l-spmi-wled`、`wled@d800`）。sheng 的 `AppleARMBacklight.cpp` 正是 KTZ8866 双控制器实现，寄存器序列可复用，要换的是 I2C SE、`hwen-gpio`、`kMaxLevel`/`kSeA/kSeB`。
  - ⚠️ **第一优先要确认**：面板背光到底由 **KTZ8866** 还是 **PM8150L WLED** 驱动（两者都在 FDT 里），挂错就点不亮。
- **三步判据**：① `IOMobileFramebuffer` 服务发布、backboardd 能建 surface（不再报 `Failed to create IOSurfaceAccelerator`）② CPU 拷贝一帧上屏（屏上可见、swap 计数增长）③ 背光 min/mid/max 可读回（`[UniXNU backlight] physical brightness control selected`、`L` 行 `st=4`）。
- **风险**：splash 区 `0x9C000000` 在 **bank0**（我们不拥有 bank0，与 GPU 的 ZAP/cmd-db 是同一个未验证问题）；无 DPU/DSI 驱动时 vsync 只能定时器近似。

**进度**：☑ 调研 · ☐ 组件接入 · ☐ CPU 拷贝上屏 · ☐ vsync · ☐ 背光

## 4. 触控（优先级 2，调研完成）

- **硬件 ✅**：`himax_ts@0`（`Phimax,hxcommon`），属性 `himax,irq-gpio`、`himax,rst-gpio`、`himax,panel-coords`、`himax,display-coords`、`himax,touch-game-param-config{1,2,3}`；电源 `touch_vddio_vreg`；Xiaomi 包装节点 `xiaomi-touch`。**Himax 走 I2C**。
- **现成资产**：`ShengHidInput`（通用层：把坐标变成 `IOHIDDevice`，产出 `late.o`，**可原样复用**）+ `ShengNovatekTouch`（设备层：NT36532 over **GENI SPI**，Himax 要替换的就是这一层）+ `QcomGeniSpi`（SPI 原语）。
- **⚠️ 传输层缺口**：UniXNU **没有 GENI I2C 组件**；但 sheng 的 `GeniI2c.h`（背光也用）是可移植的状态机 ⇒ dagu 需要一份 GENI I2C 原语，**背光与触摸共用**，放 `UniXNU-dagu/package/`。
- **最小实现**（单点触控）：复位（`rst-gpio`）→ I2C 探测 ID → 写初始化表 + game-param → `irq-gpio` 中断 → 解析报告包 → `panel-coords`/`display-coords` 映射 → 交给 `ShengHidInput`。
- **要改**：新增 `package/DaguHimaxTouch.cpp`、`package/GeniI2c.h`（移植）、`scripts/build-dagu-touch.py`；`board.toml` 加 `ShengHidInput` 组件 + 新脚本 archive + `touch=1`；`dagu_defconfig` 开关待定；DTS 暂不加节点。
- **三步判据**：① `IOHIDDevice` 出现 ② 触摸有坐标输出 ③ SpringBoard 响应点击（依赖显示先起）。
- **未知**：Himax 具体型号（决定初始化表）、I2C 从地址与所在 SE、`rst/irq` GPIO 号、是否要下固件、坐标矩阵/旋转。

**进度**：☑ 调研 · ☐ GENI I2C 原语 · ☐ Himax 初始化 · ☐ HID 上报 · ☐ 校准

## 5. 音频（优先级 5，调研完成）

- **iOS 侧（✅ 从 IPSW kernelcache 抽出 237 个 kext 核对）**：iOS 17 用 **IOAudio2 家族**——`IOAudio2Family` + `AppleEmbeddedAudio`（PlugIns：`AppleCS42L83Audio`/`AppleCS46L10Audio`/`AppleHawkingAudio`/`AppleMAX98723Amp`）；**没有 AppleHDA，也不存在 IOAudioFamily(v1)**。匹配键全是 Apple 自有节点名（`audio-control,cs42l83` 等）⇒ CS35L41/WSA881x/WCD938x **没有任何现成 Apple 驱动可吃**。
- **用户态**：内建音频是 **AudioServerPlugIn**（`BuiltinAudioPlugin.driver`，`kAudioServerPlugInTypeUUID`），其 `AudioServerPlugIn_IOKitUserClients` 列出 **`IOAudio2DeviceUserClient`**、二进制含 `ASDTIOA2Device` ⇒ 内核只需发布 IOAudio2 设备 nub + user client，用户态可自写 HAL 插件（sheng 有 `ShengAudioPlugIn.c` 形态）。风险：插件安装路径在 sealed root 上，**待验证**。
- **dagu 硬件（✅ stock FDT）**：WCD938x（`bolero-cdc` + `rx/tx/wsa macro`）、**3 个 SoundWire master**、WSA881x ×4、CS35L41 ×4（I2C `0x41`，中断 `cs35l41_int_speaker/_rcv`）、ADSP/audioreach（`qcom,glink/adsp`、`smp2p-adsp`、`pil_adsp_region@8bb00000`、大量 `msm-dai-q6*`）。
- **判定**：
  - 让 Apple 驱动直接工作：**不可行**（personality 不匹配，且我们的 from-source 内核里没有这些 kext）。
  - **最小出声（推荐先行）**：LPASS I2S/TDM → CS35L41 **直通模式**（不下 Cirrus DSP 固件）+ GENI I2C 配置；dagu 有 `QcomGeniSpi`，GENI I2C 可从 sheng `GeniI2c.h` 移植。
  - 完整（麦克风/通话）：ADSP + GPR/audioreach + WCD938x/WSA881x，**1–3 月级**；sheng 的 `AdspProbe/ShengGpr/ShengAudioReach/AudioProbe` 是模板（`UniXNU/docs/porting/power.md` §2/§3）。
  - 纯打桩可行但收益低，优先级取决于 §6 的 SIGTRAP 归因。
- **文件级落点**：新增 `UniXNU-dagu/drivers/DaguAudio/`（`DaguAudioService.cpp`、`DaguCs35l41.c`、`GeniI2c.*`、`LpassI2s.c`、`hal/DaguAudioPlugIn.c`）、`scripts/build-dagu-audio.py`；`board.toml [kernel] archives += "build-dagu-audio.py"`、`kernel_args += dagu-audio=1`；defconfig 新开关（可能需要上游 PR，待定）；DTS 默认不加节点（沿用"驱动内常量"做法，避免 UFS 节点那类冻死问题）。
- **需要用户提供**：`/vendor/etc/audio/*`（`audio_policy_configuration`、`mixer_paths`、`acdbdata`）、`/vendor/firmware/{cs35l41*,wsa881x*,adsp*}`、Android `dmesg`（I2C 总线/中断/复位 GPIO、SoundWire 枚举、LPASS 时钟与电源域）。

**进度**：☑ 调研 · ☐ 方案定稿 · ☐ 实施

## 6. 视频编解码（优先级 6，调研进行中）

- **硬解不可行**：Apple 侧靠 `AppleAVE2.kext` + `ave2` 设备树节点 + `AppleAVE2FW_H9.im4p`，dagu 是 Qualcomm **Venus**，两者硬件与私有 ABI 完全不同。
- **软解有落点（待核）**：VideoToolbox 的解码器是用户态 CMClass 注册表，本镜像 `/System/Library/VideoDecoders/` 里只有插件形态（如 `AV1SW.metallib`），存在"注册纯软件解码器"的路线。
- **呈现依赖**：IOSurface 在 dagu 内核已可用（日志 `IOSurfaceRoot::installMemoryRegions()`），但出帧上屏要 ③GPU/④Metal 或 ①显示。
- **SIGTRAP 归因未定**：SpringBoard/mediaserverd 的 `brk #0`（`pc=0x1b642f2ec`）在 dyld 缓存里穷举 4 KB slide 后剩 `Network.framework` / `MediaToolbox.framework` 两解，**MediaToolbox 与媒体管线强相关**；需要用暂存的 trap 探针（`patches/xnu/dagu-trap-*.patch`）拿真正一致的记录再定。

**进度**：☐ 调研 · ☐ 打桩/软解方案 · ☐ 验证不崩

## 7. NPU（优先级 7，基本可划掉）

- **关键发现（⚠️ 二手待核）**：本 IPSW 的 kernelcache（`kernelcache.release.ipad7`）解出的 237 个 kext 里**没有 ANE kext**；即这套 OS 镜像本身不依赖 ANE，CoreML 在没有 ANE 设备时按官方行为回落 CPU/GPU。
- **结论**：**NPU 不阻塞本移植**；dagu 的 Hexagon 暂不需要驱动。若要跑 CoreML 加速，才需要另立"ANE 桥接 / Hexagon fastrpc"课题（长期、不推荐现在做）。

**进度**：☑ 结论（不做） · ☐ 若将来需要再评估

## 8. 总体进度

| 阶段 | 内容 | 状态 |
|---|---|---|
| 0 | 基线：无探针的干净镜像 | ☑ `boot-clean1-20261118.img`（kernel `3cf7598a`，boot `22c86b35`） |
| 1 | 显示 CPU 拷贝上屏 + 背光 | ☐ 调研完成，待开工 |
| 2 | 触控 HID 上报 | ☐ 调研完成，待开工 |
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
- 调研报告：`docs/research/gpu-a650.md`（363 行）、`display.md`、`touch.md`、`media-audio-video-npu.md`（均逐条出处）

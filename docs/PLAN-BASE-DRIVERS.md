# dagu 基础驱动计划（living document）

> 版本 v0.2 · 2026-11-18 · 本文档随进度修改；每节末尾的「进度」行是权威状态。
> v0.2 = 三个子任务的独立复核结果并入（原始差异报告：`docs/research/crosscheck-*.md`，摘要见 §10）。
> 证据分级：✅ 已在本机代码/FDT/日志里核对；⚠️ 来自设备记录或二手资料，未亲手核对；❓未知。
> 详细取证见 `docs/research/`（GPU 已有完整报告）。

## 0. 总览

| # | 驱动 | 现状 | 关键依赖 | 参考实现 | 量级 | 风险 | 优先级 |
|---|---|---|---|---|---|---|---|
| ① | 显示 + 背光 | 只有固件 GOP 帧缓冲 | 190 槽 ABI、`[kernel.embedded_components]`、late 归档 report 校验、KTZ8866×2（`i2c@a8c000`/`a84000`，WLED 已 disabled） | sheng `build-gop-legacy-display.py` + `AppleARMBacklight` | S–M | 中：bank0 扫描内存 | **1** |
| ② | 触控 | 无 | QUPv3 SPI（`QcomGeniSpi` 可复用，4 MHz + `spi-cpha`）、Himax 协议、IOHIDDevice | `ShengHidInput`（通用）+ Novatek 传输骨架 | S–M | 中：Himax 型号/固件未知 | **2** |
| ③ | GPU（A650） | 无（`CONFIG_XNU_NATIVE_ADRENO` 未开） | ZAP/SQE/GMU 固件、SMMU、bank0 映射 | `A650Gmu` kit（pipa 已写）+ `FFT-infra/Adreno650`（alioth 实机到桌面） | M–L（1–3 周） | **高**：ZAP 签名、bank0 不可映射 | **3** |
| ④ | Metal | 无 | ③ + Turnip/插件/GPU addon | `AdrenoMetal`（`os_abi` 已含 21H461） | M（天级，依赖③） | 中 | 4 |
| ⑤ | 音频 | 无 | CS35L41/WSA881x、GENI I2C/SoundWire、ADSP | 无现成组件 | ? | 高：iOS 音频栈与 Qualcomm 拓扑不匹配 | 5 |
| ⑥ | 视频编解码 | 无 | **半虚拟化 VideoToolbox**（guest 驱动 → 内核 VT host → 自写 VPU 驱动），sheng 已实现 | sheng `AppleVideoToolboxParavirtualizationDriver` 路线 | M–L | 中高：VPU 世代不同（Venus），设备侧重写 | 6 |
| ⑦ | NPU | 本 OS 镜像无 ANE kext ⇒ 不阻塞 | — | — | — | 无（若将来要 CoreML 加速另立课题） | 不做 |

> **v0.2 新增 P0（音频/视频/Metal 的共同前置）**：dagu 还没有 addon 交付链——`board.toml` 没有
> `[payload.runtime]`，`kernel_args` 没有 `gpu-addon=1`，`make-gpu-addon.py` 从未接线。任何用户态
> 插件（音频 HAL、GPU Metal 插件）都要先有这条链，见 `docs/research/crosscheck-media-npu.md`。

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
4. `a650_sqe.fw` 是否去掉首 dword（A740 注释是唯一线索）。**v0.2 定论：不去**——`a6xx_ucode_check_version()`
   对 a650 读 `buf[0]`（`(buf[0]&0xfff) >= 0x095`），装载侧整文件建 BO 且 `CP_SQE_INSTR_BASE` 指向文件起点，
   应加版本门限做前置拒绝。
5. **v0.2 降级**：kernel BO 起始 VA「必须上移到 0x120000 之上」是推论，不是上游事实；只要求 ≥0x120000
   （`docs/research/crosscheck-gpu-a650.md` §1 给了三条闭环路径）。
6. **v0.2 新增（最危险）**：A650 的 preemption record 布局与 A740 不同（A6xx 单 `struct a6xx_preempt_record`，
   `CP_CONTEXT_SWITCH_SMMU_INFO` 直接写 0）。**单 ring 阶段可完全绕开**，不阻塞 P0–P4。
7. **v0.2 新增**：`derive-a740-*.py` 的参数化被低估——`GPU[]` 清单混了 7 个 A7XX-only 寄存器，改成 A6XX 会
   在 `resolve()` 早失败；需先拆三组。A650 还缺三个 catalog 字段：`.gbif_cx`、`.gmu_cgc_mode=0x00020202`、
   `.prim_fifo_threshold=0x00300200`。
8. **v0.2 新增**：dagu 的 `rscc` 在 GPU 节点、不在 GMU 节点 ⇒ `NativeAdrenoGmuPlatform` 的五窗口绑定会错位，
   板级 glue 要按 dagu 的节点重排。
9. **v0.3 实测**：ZAP 不是普通固件——vendor 内核用 **`subsys-pil-tz soc:qcom,kgsl-hyp`** 装载
   `a650_zap.mdt`+`.b02`，并映射到 **`0xea300000`**（TZ/SCM 认证）；SQE/GMU 才是 kgsl 自己
   `request_firmware` 装的。⇒ 我们的内核只有三条路：①实现等价 SCM PIL；②BO + SCM 传物理地址
   （`unixnu-adreno6xx` 的做法）；③复用 Android 已装载的映射（不可靠）。**这条必须在 P1 之前定方案。**
10. **v0.3 实测**：`kgsl-smmu` 是 **6 个 SMR register groups** 的 stream-matching（不是线性 SMR），
   CTTW 被 FW 覆盖成 non-coherent；IOMMU 上下文：gmu_user=32、gmu_kernel=33、gfx3d_user=34、
   gfx3d_secure=35。板级 glue 的 SMMU 编程要按 6 组来。
11. **v0.3 实测**：面板确定为 **`qcom,mdss_dsi_l81a_42_04_0a_dual_dphy_video`**（dual-DPHY、video 模式），
   DSI PLL 是 7nm 版本；背光 i2c5=KTZ8866B、i2c6=KTZ8866A（max 2047）。

**进度**：`[ ] P0 [ ] P1 [ ] P2 [ ] P3 [ ] P4 [ ] P5 [ ] P6`

## 3. 显示 + 背光（优先级 1，调研完成）

- **现状**：UEFI 已点亮面板，GOP 帧缓冲 `0x9C000000`、1600×2560、stride 6400 B；XNU 只用 `dagu-video-physical.patch` 把它映射成 kprintf 控制台。
- **v0.2 解险**：`0x9C000000` 在 bank0 并不可怕——`video_console.c:2885-2889` 每个 boot 都在对这块做 `ml_io_map_unmappable`，风险已被现状证伪；剩险只在 IOMemoryDescriptor 路径。
- **v0.2 前置（B1，会挡第一次构建）**：archives 在 prelink 之前运行，而 `tree/build/xnu-prelink/` 为空 ⇒ 一开 `CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y` 首建就报 `No reference candidate available`。必须先照 alioth 加 `configs/dagu_bootstrap_defconfig` 跑一遍（`alioth-bangbang0822.toml:74`），再正常构建。
- **v0.2 修正**：「190 槽缺一即 panic」过强——只有 9 个 pure 槽需要 guard（`[211,213,245,246,306,307,337,338,345]`），owned 方法被脚本限为 15 个；`dagu-video-physical.patch` 与 GopFramebuffer **不冲突也不替换**（`PE_current_console` 返回物理 `v_baseAddr`，见 `pe_init.c:544-549`）。
- **iOS 侧**：`NativeLegacyDisplay.cpp`（`IOMobileFramebufferLegacy`，**190 槽 ABI，缺一即 `unclassifiedNNN()` panic**）；`NativeGOPPresenter.cpp`（帧所有权与交接，`transfer()` CPU 拷贝 / `native_gop_gpu_offer()` GPU 拷贝）；`NativeGOPWire.h`（唯一线上 ABI，格式 `NGP_BGRX8888`/`RGBA16F_*`，尺寸全 `static_assert` 锁死）。
- **接入的两个机制坑（✅ 已核对源码）**：
  1. **`component:GopFramebuffer` 会静默空转**：`archive_plan()` 只把「`build` 非空且 `build_stage=="kernel"`」的组件展开成 recipe（`scripts/unixnu/kernel.py:117-119`），而 GopFramebuffer 是 `build=[]` + `build_stage="embedded"`（`components.toml:224-225`）⇒ 必须改用 **`[kernel.embedded_components]`** 把组件 ID 映射到归档命令，且同一命令在 `[kernel] archives` 中**恰好出现一次**（`kernel.py:122-129`；同 ID 再写 `component:` 会硬报错）。
  2. **late archive 是硬契约**：`XNU_NATIVE_LEGACY_DISPLAY=1` 时构建脚本只认 `build/native-legacy-display/libNativeLegacyDisplay.late.a`，并 `-Wl,-force_load` 整包塞进内核（`build-xnu-4k-baseline.sh:683-694`）；链接前还会用同名 `build-report.json` 校验 `archive_sha256` 与每个 `source_sha256`，不符直接 "Rebuild and qualify…" 失败 ⇒ dagu 版脚本必须把产物装到该路径并写报告。
- **defconfig**：`CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`（`kernel.py:18` 把 `CONFIG_XNU_*` 转成 `XNU_*` 变量；`build-xnu-4k-baseline.sh:371,382` 注入，stamp 触发 `IOUserClient.cpo` 重编）。dagu 目标是 iOS 17 ⇒ 走 LEGACY，不用 `NATIVE_MOBILE_DISPLAY`（那是 24A446/27 的 190 槽骨架，未实现的槽全 panic）。
- **kernel_args 要逐阶段开**（`NativeLegacyDisplay.cpp` 有对应开关）：`vsync=120`、`offline-legacy-pm=1`、`offline-legacy-phase=4`、`offline-legacy-register=1`、`offline-legacy-gop=1`、`offline-legacy-transfer=1`、`offline-legacy-validate=1`、`offline-legacy-retire`/`-cpu-present`，调试期 `log-display=1`。**不要一次全上**。
- **背光（✅ FDT 实测，结论已定）**：`ktz8866a` = `/soc/i2c@a8c000/ktz8866@11`，`ktz8866b` = `/soc/i2c@a84000/ktz8866@11`，两者 `reg=0x11`、`status=ok`、`ktz8866,hwen-gpio=<0x65 0x8b 0>`（TLMM GPIO 139）；而 `qcom,pm8150l-spmi-wled`（`wled@d800`）**`status="disabled"`** ⇒ **面板背光由 KTZ8866 驱动，WLED 不参与**（此前"二选一未定"的问题已关闭）。
  - 与 sheng 参考（`UniXNU-sheng/package/AppleARMBacklight.cpp`，`kSeA=0xa84000`/`kSeB=0x988000`）相比，dagu 只需把 **`kSeA`/`kSeB` 换成 `0xa8c000`/`0xa84000`**；`kAddress=0x11`、`kBrtLsb=0x04`/`kBrtMsb=0x05`、`kMaxLevel=2047`、`kStepMs=16` 等可原样复用。
  - 缺件：`GeniI2c.h`（`geni_i2c_prepare/start/event/timeout`）与 sheng 的 `build-gop-legacy-display.py` **不在本机**，需从 GitHub 取（唯一外部依赖）；`armcpu_spi_attach` 由 `ArmCpu.cpp` 提供，dagu 已选 `ArmCpu` ✅。
- **DTS**：**先不加节点**。驱动不匹配 DT 节点，几何来自 `PE_current_console`；硬要求只是 provider 的 `mapDeviceMemoryWithIndex(0)` 返回 `physicalAddress==video.v_baseAddr` 且 `length==rowBytes*height`（`NativeLegacyDisplay.cpp:999-1002`），DarwinBoot provider 是否满足**待实测**。唯一的 DT 读取是 `/chosen/unique-chip-id`（缺失只退化 label，不是硬依赖）。
- **三步判据**：① 服务发布（late-probe 日志 + `IOMobileFramebuffer` 可见，backboardd 不再报 `Failed to create IOSurfaceAccelerator`）② CPU 拷贝一帧上屏（present/complete 计数增长 + 屏上可见）③ 背光（`[UniXNU backlight] physical brightness control selected`、`L` 行 `st=4`、`xerr=0`、`native_backlight_stats[3]/[4]` 两引擎都有读数）。
- **风险**：`0x9C000000` 在 **bank0**（非 owned DRAM，与 GPU 的 ZAP/cmd-db 同一问题）；无 DPU/DSI 驱动时 vsync 只能定时器近似。

**进度**：☑ 调研 · ☐ 取 sheng 参照 · ☐ dagu 版脚本 · ☐ 服务发布 · ☐ 一帧上屏 · ☐ 背光

### 3.1 v0.3 实测：sheng 的显示接线已拿到（`git clone https://github.com/UniXNU/UniXNU-sheng`，公开仓）

对照 sheng 的 `board.toml` / `configs/sheng_defconfig`，dagu 的 P1 需要照抄这几项（差异只是没有 GPU）：

| 位置 | sheng 的做法 | dagu 要做的 |
|---|---|---|
| `[components] include` | `"GopFramebuffer"` | 加同一项（`os_abi` 已含 21H461） |
| `[kernel.embedded_components]` | `GopFramebuffer = "build-gop-legacy-display.py"`（因为 `build_stage=embedded` 且 `build=[]`，`component:` 方式会静默空转） | 同，且该命令在 `[kernel] archives` 里**恰好出现一次** |
| `configs/dagu_defconfig` | `CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`（`CONFIG_XNU_NATIVE_MOBILE_DISPLAY=n`） | 同 |
| `kernel_args`（CPU 呈现最小集） | `offline-legacy-register=1 offline-legacy-gop=1 offline-legacy-unit-scale=2 offline-legacy-pm=1 offline-legacy-validate=1 offline-legacy-transfer=1 offline-legacy-cpu-present=1 offline-legacy-phase=4 offline-mobile-graphics-load=1 offline-mobile-graphics-client=1 vsync=120 backlight=1 fb-bgra=1`（`fb-gpu=1` 是 GPU 拷贝，先不要） | 先照抄，`vsync` 按 L81A 面板实测再调 |
| 构建脚本 | `scripts/build-gop-legacy-display.py`（iOS 17 专用，arm64 断言；调用 `scripts/audit-mobile-graphics-legacy.py` 产出 `build/display-analysis/mobile-graphics-legacy-abi.json`；读 `build/xnu-prelink/` 里的 candidate 符号） | 从 sheng 复制并改 `kernel_target`（ARCH/IOS_VERSION/TRIPLE），放到 `UniXNU-dagu/scripts/` |
| 背光 | `package/AppleARMBacklight.cpp` + `GeniI2c.h`（KTZ8866，GENI I2C） | 复制 + 改成 dagu 的两片 KTZ8866（i2c5=8866B、i2c6=8866A，max 2047） |

**B1 重新评估（好消息）**：`scripts/unixnu/kernel.py:250-265` 在 `build/xnu-prelink` 缺 compile record / fakeroot 头时**会自动跑一次 bootstrap pass**（`XNU_BOOTSTRAP=1`、`XNU_BOOT_PROGRESS=0`）。所以 `dagu_bootstrap_defconfig` **不是必须**，真正要做的是把 bootstrap pass 产出的内核**放到 `tree/build/xnu-prelink/` 下**，让 `build-gop-legacy-display.py` 能取到符号（alioth 记录里的做法是"publish the pass's kernel under both candidate names"）。

**P1 任务表**

1. 复制 `build-gop-legacy-display.py` + `kernel_target.py` 到 `UniXNU-dagu/scripts/`（改 ARCH/IOS_VERSION）。
2. `board.toml`：加 `GopFramebuffer` 组件、`[kernel.embedded_components]`、`archives` 一条、`kernel_args` 的 offline-legacy-* 子集（无 `fb-gpu`）。
3. `configs/dagu_defconfig`：`CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`。
4. 跑一次冷构建（会自动 bootstrap），把 bootstrap 内核发布到 `tree/build/xnu-prelink/`，再完整构建。
5. 启动验证：`offline-legacy-phase=4` 的日志行、`IOMobileFramebuffer`/`MobileFramebuffer` 是否发布、屏上是否出现 swap。
6. 通过后接背光（`backlight=1` + KTZ8866 双片）。

## 4. 触控（优先级 2，调研完成）

- **硬件（✅ FDT 实测，v1 的 "I2C" 结论已纠正）**：`/soc/spi@990000/himax_ts@0`、`compatible="himax,hxcommon"`、`reg=<0>`（CS0）、`spi-max-frequency=0x3d0900`（**4 MHz**）、带 `spi-cpha` ⇒ **QUPv3 SPI，不是 I2C**。
  - 中断 `himax,irq-gpio=<&tlmm 0x27 0x2008>` → **GPIO 39**，上升沿；复位 `himax,rst-gpio=<&tlmm 0x64 0>` → **GPIO 100**；`panel-coords`=`display-coords`=`<0 0x640 0 0xa00>` → **1600×2560**；`report_type=1`；`touch_vddio_vreg`（regulator-fixed，enable GPIO 69，stock `status="disabled"`）。
- **好消息**：既然是 SPI，`QcomGeniSpi` **可以直接复用**（`geni_spi_setup/set_clock/transfer` + 已实现 `SE_SPI_CPHA`），**不需要**我之前以为要移植的 `GeniI2c.h`。
- **现成资产**：`ShengHidInput`（`NativeHidInput : IOHIDDevice`，report 3 十指 6 字节/指、0..32767 归一、seqlock 全局 `native_touch_seq/_count/_xs/_ys/_ids` + `native_touch_set_sink`）—— **通用层，可原样复用**；`ShengNovatekTouch` 是 NT36532 的 **SPI** 协议（`nvt_bus{ctx,xfer,delay_ms}`），**传输层可复用、协议层要重写**。
- **Himax 最小实现**：① 供电/复位（GPIO 100，HX 公开参考是 `rst=1→20ms→rst=0→~1ms`，极性待核）② SPI CPHA/CS0 @4 MHz（SE 时钟源/DFS 档位待定）③ 读 chip/product id ④ 固件（是否需主机下发 `.bin` **未知**，最小实现先假设片上已有）⑤ 开报点（`report_type=1`，中断后读「1 字节 header + 定长 body」）⑥ GPIO 39 上升沿中断，搭不起来用轮询兜底。
- **HID 侧不用动**：`NativeHidInput` 需要板级 probe（allocate→attach→start + 注册元类），且必须被 archive 且有入向引用才进内核（纯 `.a` 会被链接器丢掉，fuxi 的先例）；`build-sheng-hid-input.py` 不是普通编译——它从 prelink kernelcache 校验 IOHIDFamily 的 207 槽 vtable、`sizeof(IOHIDDevice)==0xd0` 后**生成** `OriginalHidDeviceABI.h`，并用 objcopy 移除 `__mod_init_func` 推迟元类注册。
- **改动清单**：新增 `UniXNU-dagu/package/DaguHimaxTouch.cpp`（供电/复位/SPI/中断/读点/坐标）、`scripts/build-dagu-touch.py`；`[kernel.embedded_components]` 或 archives 接 `ShengHidInput`；`kernel_args` 加 `touch=1`/`dagu-touch-poll=1`（兜底）；DTS 暂不加节点。
- **三步判据**：① `IOHIDDevice` 出现（`NativeHidInput` 注册）② 触摸有坐标输出（sink 计数）③ SpringBoard 响应点击（依赖显示先起）。
- **未知**：Himax 具体型号与是否需固件、SE 时钟源/DFS/RPMh 投票、rst 极性与上电延时、报告 body 长度与字段布局、坐标轴向/镜像。

**进度**：☑ 调研 · ☐ 板级 probe · ☐ SPI+复位 · ☐ 读点 · ☐ HID 上报 · ☐ 校准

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

- **v0.2 修正：硬解路线存在，sheng 已跑通**——不是逆 Apple 编码器私有 ABI，而是走 Apple 的**半虚拟化**路径：
  `AppleVideoToolboxParavirtualizationDriver`（guest）→ 内核 VT host → 自写 VPU 驱动
  （`UniXNU/docs/.vitepress/device-records/sheng.toml`，`area.id="video"` `status="implemented"`，
  H.264 与 HEVC 4K 10-bit 出画，根内核 +120 KiB 文本，无编码器）。dagu 与 sheng 的差别只在 VPU 世代
  （Venus vs iris）：**host 侧可复用，设备侧重写**。原「`AppleAVE2.kext`+`ave2`+`H9.im4p`」只适用于
  直接驱动 Apple 硬件编码器，不是本项目的路线。
- **软解有落点（待核）**：VideoToolbox 的解码器是用户态 CMClass 注册表，本镜像 `/System/Library/VideoDecoders/` 里只有插件形态（如 `AV1SW.metallib`），存在"注册纯软件解码器"的路线。
- **呈现依赖**：IOSurface 在 dagu 内核已可用（日志 `IOSurfaceRoot::installMemoryRegions()`），但出帧上屏要 ③GPU/④Metal 或 ①显示。
- **SIGTRAP 归因未定**：SpringBoard/mediaserverd 的 `brk #0`（`pc=0x1b642f2ec`）在 dyld 缓存里穷举 4 KB slide 后剩 `Network.framework` / `MediaToolbox.framework` 两解，**MediaToolbox 与媒体管线强相关**；需要用暂存的 trap 探针（`patches/xnu/dagu-trap-*.patch`）拿真正一致的记录再定。

**进度**：✅ 调研（v0.2 结论已修正） · ☐ host/设备侧拆分 · ☐ 验证不崩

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

## 10. v0.2 交叉核对修正汇总（2026-11-18）

三个独立子任务各自核对后再并回本文档；原始报告在 `docs/research/`：

| 报告 | 覆盖 | 最重要的结论 |
|---|---|---|
| `crosscheck-display-touch.md` | 显示 + 触控 | B1 前置（bootstrap defconfig）；bank0 已解险；190 槽里只有 9 个 pure 槽必须 guard；`build-sheng-hid-input.py` 可直接复用（按 OS profile 的 IOHIDFamily 哈希判定，与 sheng 候选无关） |
| `crosscheck-gpu-a650.md` | A650 内核后端 | 主路线成立；`a650_sqe.fw` 不去首 dword；A650 preemption 布局与 A740 不同（单 ring 可绕开）；A650 不是 legacy GMU（需 RSCC + icache）；Turnip 侧不是风险点（a650=gen3 一等公民） |
| `crosscheck-media-npu.md` | 音频/视频/NPU | 视频改走**半虚拟化 VT**（sheng 已实现）；音频 HAL 插件挂载与 24 MHz→19.2 MHz、Thunderbolt 传输类型等细节；**addon 交付链是共同 P0**；NPU 可划掉（换 26/27 profile 时需重查） |

### 10.1 优先级（v0.2 修订）

```
P0  addon 交付链（[payload.runtime] / gpu-addon=1 / make-gpu-addon.py 接线）
P1  ①显示+背光（含 B1 bootstrap defconfig 前置）
P2  ②触控（IOHIDDevice + QUPv3 SPI）
P3  ③A650 GPU 内核后端（P0–P4 单 ring，先绕开 preemption）
P4  ④Metal（Turnip ios target + 插件 + addon）
P5  ⑤音频 / ⑥视频（半虚拟化 VT，设备侧重写 VPU）
—   ⑦NPU 不做
```

### 10.2 仍在台账上的未知

1. 面板是否仍由 DPU 自动刷新（决定要不要碰 MDP/DSI）——看 kprintf 文字是否真的在屏上滚动。
2. DarwinBoot provider 的映射覆盖面与长度。
3. 触摸控制器型号（Himax?）与其固件是否存在。
4. A650 kernel BO 的起始 VA（只剩闭环验证，不是阻塞项）。
5. GPU 固件三个文件的体积与 sha256（等用户从 Android vendor 侧取）。
6. SpringBoard/mediaserverd 的 SIGTRAP 归因（两个暂存探针都不可用：一个在关中断路径打印、一个 copyin 分配；要重做需换成不分配的记录方式）。

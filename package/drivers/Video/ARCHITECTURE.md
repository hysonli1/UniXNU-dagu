# package/drivers/Video — 视频硬件编解码子系统架构（living）

> **计划与进度看 [`PLAN.md`](PLAN.md)**。本文件只讲架构：分层、契约、硬件规范、数据通路、判据。
> **本文是架构与硬件事实的单一事实来源**；改架构级内容（入口、协议、寄存器、模块边界、投递链）
> 时**直接改对应章节**并在 §8 变更记录留一行，不要往文末追加"补充说明"。
>
> 最后更新：**2026-12-14（v154）**——M2 `AppleD5500` 服务（v138–v145）、M3 真实码流/OPP/4K（v146–v151）、M4 `NV12_128` 零拷贝（v152）、M4.5 多会话/缓存门禁/拆锁（v153/v154）全部真机验收；**下一焦点 M5 硬件编码**。
> 目录沿革：本包 2026-12-16 按「1 个一级目录 = 1 个 `.a`」规范迁回顶层单包目录（旧媒体目录口径的迁移细节见 §8）；
> 2026-12-17 整仓重整后现位于 **`package/drivers/Video/`**（同层 `package/drivers/Audio/`）。

---

## 0. 现在在哪里（一页读懂）

**一句话**：用 **Venus（IRIS2）真硬件**解码 H.264/HEVC，让 21H461 的
`VideoToolbox → H264H8.videodecoder → IOService("AppleD5500")` 这条**原封不动**的苹果栈落到我们的
`AppleD5500` 兼容服务上，NV12 **零拷贝**直写 `IOSurface`，由 DPU 直接扫描上屏。

**当前状态（2026-12-15，v159）：M0–M4.5 解码 + M5.0/M5.1 编码全部真机验收通过。** 解码链路端到端打通并被
Safari 真实使用（4 路并发含 90 Mbps 4K30/4K60，1,903/1,903 帧 100% 零拷贝、`err=0`）；编码侧由路线 A
`AppleVideoToolboxParavirtualizationDriver`（`,ver=3`）接住 `videocodecd`，WebCodecs H.264/HEVC 7/7 用例
**全 10/10、`ts=0` 零丢帧**（机制与协议见 §3.7）。
**下一焦点 = 顺延项**（`realtime` 的 `ftvc` 路由、长稳/Jetsam、UBWC、10-bit/P010、VP9 P2）。

| 层 | 现状 | 依据 |
|---|---|---|
| 用户态苹果栈（`videocodecd`/`H264H8.videodecoder`） | ✅ 8 selector 契约逐字节定死，真机已跑通 | [`include/AppleD5500Abi.h`](include/AppleD5500Abi.h) |
| Annex-B 转换（AVCC/HVCC → 起始码） | ✅ 改按 NAL 长度切片（v147 修起始码碰撞） | [`codec/AnnexBConverter.cpp`](codec/AnnexBConverter.cpp) |
| 真实码流准入（SPS / caps） | ✅ H.264/HEVC 8-bit 4:2:0 至 4K@60；10-bit/8K 拒回软解 | [`codec/SpsParser.cpp`](codec/SpsParser.cpp)、[`codec/VideoCodecCaps.h`](codec/VideoCodecCaps.h) |
| `AppleD5500` IOKit 服务 | ✅ **v138–v145 真机**（双归档、开机自动发布、`IOSurface` 13 符号绑定） | [`services/`](services/)、[`services/README.md`](services/README.md) |
| Venus 硬件规范（寄存器/时钟/GDSC/IRQ/SMMU/OPP） | ✅ 逐条取证 + 真机验证（§2） | 原厂 `hfi_iris2.c` + stock DT + [`core/`](core/) |
| 电源 / PAS / SMMU / IRQ / 队列 | ✅ GDSC `mvs0c→mvs0`、CB=71、INTID 206、`Device-nGnRnE` | [`core/Iris2Power.cpp`](core/Iris2Power.cpp)、[`core/Iris2Smmu.cpp`](core/Iris2Smmu.cpp) |
| 解码会话 | ✅ 720p60 / 1080p60（含真 B 帧）/ 4K30 / 4K60 全通 | [`core/Iris2SessionRunner.cpp`](core/Iris2SessionRunner.cpp) |
| NV12 → `IOSurface` → DPU 直扫 | ✅ **v152 零拷贝**（`NV12_128` + Dummy-Page，seed 递增） | [`services/DaguVideoSurface.cpp`](services/DaguVideoSurface.cpp) |
| 多会话 / 缓存门禁 / 锁面 | ✅ **v153/v154**（`sessions[6]`、fail-closed `dc civac`、两阶段拆锁） | [`core/Iris2Device.cpp`](core/Iris2Device.cpp)、[`core/DaguVideoEntry.h`](core/DaguVideoEntry.h) |
| 硬件编码 | ✅ **M5.0/M5.1（v155–v159）**：`VtParavirt` 服务 + 协议状态机 + IRIS2 venc，WebCodecs 10/10 零丢帧 | [`services/VtParavirtCore.cpp`](services/VtParavirtCore.cpp)、[`services/VtParavirtService.cpp`](services/VtParavirtService.cpp)、[`services/VtParavirtWire.cpp`](services/VtParavirtWire.cpp) |

**里程碑**：M0 ✅ ｜ M1 ✅（v136 bit-exact）｜ M1.5 ✅（v137 bit-exact）｜ M2 ✅（v145）｜ M3 ✅（v151）｜
M4 ✅（v152）｜ M4.5 ✅（v154）｜ **M5.0 ✅ / M5.1 ✅（v155–v159）**。

---

## 1. 21H461（`iPad7,1`）视频解码链路

### 1.1 进程与框架拓扑

```
MobileSafari / mediaplaybackd / TV.app
   └─ AVFoundation → VideoToolbox (VTDecompressionSession)
        └─ videocodecd            （XPC 服务，跨进程持有解码会话）
             └─ VideoToolbox.framework 内 H.264/HEVC 解码器插件
                  └─ H264H8.videodecoder        ← arm64 dylib，同一份同时服务 HEVC
                       └─ IOServiceMatching("AppleD5500")
                            └─ AppleD5500UserClient（IOUserClient 子类）
                                 └─ AppleD5500.kext 220.6.1
                                      └─ 【我们的目标】原生 AppleD5500 兼容服务 → Venus/IRIS2
```

三条铁的事实（决定了整个 ABI 契约的形状）：

1. **`H264H8.videodecoder` 是 H.264 与 HEVC 共用的唯一硬件解码插件**。名字里的 "H264" 是历史包袱；
   HEVC 走同一 dylib、同一个 `AppleD5500` 服务，由 IORegistry 布尔 **`HEVCSupported=true`** 门控。
   ⇒ 我们只需实现**一套**服务，不必分 H.264/HEVC 两个类。
2. **21H461 上唯一内置硬件解码 kext 是 `com.apple.driver.AppleD5500`（220.6.1）**，
   UserClient 为 `AppleD5500UserClient`。**没有** `AppleAVD`、**没有** `AppleVXD`、**没有**
   `ParavirtDriver`。⇒ sheng（SM8550）那条 paravirt 路线在 21H461 的**解码**上**不可用**，
   只能做**同名 IOService 接管**。（编码方向相反，见 §2.7/§6：paravirt 的 entitlement 已在 `videocodecd` 里。）
3. `AppleD5500OpenConnection` 会读 defaults 域 `com.apple.AppleD5500Framework`
   的两个键 `H3_MSVDX_UseAsyncDecode` / `H3_MSVDX_PowerMode`
   （[`include/AppleD5500Abi.h:60-64`](include/AppleD5500Abi.h)）。⇒ 行为可被 defaults 影响，
   调试期可以用它把异步解码关掉做对照，**不要把行为写死**。

### 1.2 `AppleD5500` 外部方法契约（8 selector，逐字节实证）

8 条 selector 的入参/出参字节数由两侧独立对齐，**一处不符即 `kIOReturnBadArgument`**：

| sel | 名称 | structIn | structOut | 语义 / 约束 |
|---|---|---|---|---|
| 0 | `CreateDecodeDevice` | `0x110` | `0x48` | 建解码设备（kext 硬检查 `state==1`，即 **`sel7` 必须已先调**）；`+0x00` width、`+0x04` height（16 对齐）、`+0x08` `streamInitBytesAndNalLen`（低 24 位 = ring 内已有效字节数 SPS/PPS，高 8 位 = NAL 长度前缀宽度）、`+0x0C` `nalLengthSize`（1/2/4）、`+0x10` codecType（`u8`）、`+0xA0` `ringSurfaceId`（码流 ring 的 IOSurfaceID，记录区在 `base+ringSize+0x410*(frameIndex&0xF)`）；出参 `+0x08` = `sessionId` |
| 1 | `DestroyDecodeDevice` | `0x004` | `0x084` | 拆设备；出参 `+0x00` 副缓冲数（`u16`）、`+0x02` 主缓冲数（`u16`）、`+0x04` 主槽号 `u16[32]`、`+0x44` 副槽号 `u16[32]`（用户态按 `+0x02` 计数逐项 `releaseBuffer`）；调用后 `state=3` |
| 2 | `DecodeFrame` | `0x858` | `0x410` | 送一帧 + 取回 0x410 完成记录；入参 `+0x18` `fps`（合法 23..481）、`+0x28` `drmFlags`（H.264 非 0 → `0x136`）、`+0x40`/`+0x440` 两张加密子样本/切片偏移表（`u32[256]`，明文恒 0）、`+0x850` `enableIOFenceMode`（`{0,1}`）；出参 `+0x9C` 是 **`ringOffset`**（⚠️ 不是 `IOSurface::seed`） |
| 3 | `MapPixelBuffer` | `0x008` | `0x004` | 映射像素缓冲；入参 `{slot, ioSurfaceId}`，**`slot` 必须 `< 0x81`**（合法 `0..0x80`；越界返回 `0x134`） |
| 4 | `UnmapPixelBuffer` | `0x004` | `0x004` | 解映射；`slot` 同上，**必须 `< 0x81`**（越界 `0x134`） |
| 5 | `SetCryptSession` | `0x018` | `0x004` | 加密会话（未启用时也是合法 no-op） |
| 6 | `GetSessionId` | `0x004` | `0x004` | 出参 `+0x00` = `sessionId`（kext `*out = ctx+0x2f4`，与 sel0 出参 `+0x08` 同源）；用户态 `H264H8.videodecoder` **无调用点**（只出现 0..5 + async 7），但 kext 明确实现 ⇒ 必须照样实现 |
| 7 | `SetCallback` | `0x010` | `0x004` | **异步**：`IOConnectCallAsyncMethod(conn, 7, wakePort, reference[8], 8, NULL, 0, &in, 0x10, &out4, &out4Size, cb, refCon)`；出参**必须**是非 NULL 的 4 字节缓冲（`structureOutput == NULL` ⇒ kext 直接 `kIOReturnError`；M0 记的 `out=NULL` 是错的） |

**状态机（`ctx+0x148`）**：`0 kOpen →(sel7)→ 1 kCallbackSet →(sel0)→ 2 kDeviceCreated →(sel1)→ 3 kDestroyed`，
越态一律 `kIOReturnNotReady`（`0xE00002CD`）。`sel0` 硬检查 `state==1`，所以 **`sel7` 必须先于 `sel0`**；
`sel1/sel2/sel3/sel4` 要求 `state==2`。常量（`D5500ClientState`、`kMaxPoolSlots=0x81`、
`kRingRecordCount=16`、`kRingRecordStride=0x410`、`kFpsMin=23`、`kFpsMax=481`、`kUserClientType=1`、
`kErrInvalidSlot=0x134`、`kErrUnsupportedDrm=0x136`、`kErrNoDecoder=0x138`、`kEntitlementName`）
全部在 [`include/AppleD5500Abi.h`](include/AppleD5500Abi.h) 的“常量 / 状态机 / 错误码”段，
并有 `static_assert` 锁死；`tests/test_d5500_annexb.cpp` 另有一份运行期校验。

证据链（可复核）：

- **用户态侧**：`H264H8.videodecoder`（arm64 dylib，符号未去）。每条 `bl _IOConnectCallStructMethod`
  前紧邻的 `w3`（inputStructCnt）与出参 size 存储直接读出字节数。
- **内核侧**：`D5500_dc.bin` 的 `__DATA_CONST+0xfe0` 处 8 × `IOExternalMethodDispatch`
  （每条 `0x18` 字节：`action` + `checkScalarInputCount` + `checkStructureInputSize` +
  `checkScalarOutputCount` + `checkStructureOutputSize`），8 条与用户态**逐字节一致**。
- 落盘形态：枚举 + 派发表 + 每个结构体带 `static_assert(sizeof)` 与关键 `offsetof`
  （[`include/AppleD5500Abi.h`](include/AppleD5500Abi.h) 的“编译期契约校验”段），
  `tests/` 另有独立运行期校验。

**诚实性约定（必须继续遵守）**：凡语义被数据流证明的字段用语义名（`width` / `sessionId` /
`streamInitBytesAndNalLen`），注释写明它来自哪个 `ctx+N` 偏移或哪个实参；凡语义未被证明的一律叫
`field_XXX` / `reserved_XXX`，**不猜名字、不编含义**。这条约定的代价是头文件看着"半成品"，
收益是**不会把错误语义固化进 ABI**——后者会让 M2 的调试变成猜谜。

> M2 前置逆向（`_work/modules/video/m2-apple-d5500-spec.md` §4）已把 14 处字段语义证实并落进
> 头文件；上表即修正后的口径，**§1.2 早前写的 `≥ 0x81` 是反的，正确是 `< 0x81`**。

`kDispatchTable` 里 `scalarInputCount` / `scalarOutputCount` **恒 0**：全部参数走 structure 通道。
⇒ 我们的 `externalMethod()` 实现里 `checkScalarInputCount == 0` 必须成立，否则派发层先拒。

### 1.3 为什么 DT 里绝不能出现苹果式 compatible

`AppleD5500` kext 的 `::start()` 会按 Apple 硬件属性（`vxd,*` 一类）匹配节点并
**按苹果寄存器图直接访问 MMIO**。若我们在 `dts/dagu.dts` 给它一个 `vxd,s5l8920x` 之类的 compatible，
原生 kext 会抢到**我们的** `vidc@aa00000` 窗口并用错的偏移读写 ⇒ 立即硬故障。

因此路线是：**DT 只描述高通硬件（`qcom,msm-vidc`/`qcom,kona-vidc`），
由我们的原生服务自己 `registerService()` 发布 IOService 名 `"AppleD5500"`**
（或接管发布，M2 细化）。DT 侧红线已写进 [`dts/dagu.dts:150-155`](../../../dts/dagu.dts) 的注释里。

### 1.4 M2 落地：发布顺序、`IOSurface` 绑定与异步完成

真机上这三件事任何一件错位，现象都是「服务在、但一次都不解码」，所以必须钉死：

1. **发布顺序**：`board.toml` 的 `dagu-video=1` 让 `dagu_video_module_init()` 在 `bsd_init` 早期（`DaguBoardInit`
   的 `L3_EARLY_SERVICES` prio 20 `video` 钩子，`patches/xnu/dagu-board-bsd-init.patch` → `dagu_board_init_run_bsd()`）完成
   GDSC/PAS/SMMU/HFI bring-up，随后调 `dagu_video_service_publish()`（弱符号，由 `libDaguVideoService.a`
   强定义覆盖）⇒ `AppleD5500` 在 IORegistry 里**早于 `mediaplaybackd`** 出现。晚一步，苹果栈就是
   「找不到硬件」的静默回软解。该入口**与 Display 解耦**（Display 缺席不影响视频）。
2. **`IOSurface` 符号绑定**：`kernel.macho` 对 `IOSurface*` **零导出**，只能按地址绑定 +
   **8 字节序言校验**（13 条符号，`kSurfacePrologueBytes`）；校验失败即整体不可用，**绝不盲调**。
3. **异步完成**：`sel7` 必须走 `IOUserClient::setAsyncReference64()`（不调则客户端 `CFMachPort` 跳 `0x0`）；
   每帧完成按 kext 语义 6 参数 `sendAsyncResult64(ref, status, {frame, status, rec_slot, 0, 0, 0}, 6)` 通知，
   **`args[2]` 是 `0x410` 记录槽号**（kext `0x20187fc48` 对它无掩码，客户端按它现读记录）。
4. **记录环 63 槽**：`kRingRecordCount = 63`，`n = frameIndex % 63`（非 2 的幂，不能用 `&`）。

> 归档分工（2026-12-16 起已合并为单一 `libVideo.a`，逐 TU 门禁不变）：硬件/协议层 `.o` 保持**零静态构造器**；服务层 2 个 TU 只允许
> **唯一一条** `__GLOBAL__sub_I_AppleD5500.cpp`（IOKit 服务需要 C++ 静态初始化），单独归档以免污染门禁。

---

## 2. SM8250-AC IRIS2 硬件规范

全部行号指向**设备原厂 DT** `.cache/device-dump-20261201/fdt.dts`（下称 `fdt`）与
**设备原厂 Linux 驱动** `refs/dagu/Xiaomi_Kernel_OpenSource/techpack/video/msm/vidc/`（下称 `vidc/`）。

### 2.1 地址空间（4 个窗口 + 1 个 carveout）

| 资源 | 地址 / 大小 | 作用 | 证据 |
|---|---|---|---|
| Venus 核心 | `0x0aa00000` + `0x100000`（1 MiB） | IRIS2 寄存器总窗口（VBIF/CPU/WRAPPER/TZ/NOC 全在里面） | `fdt:37580` |
| Video CC | `0x0abf0000` + `0x10000`（64 KiB） | 时钟 + 复位 + 两个 GDSC | `fdt:3722-3723` |
| Venus PAS 代理 | `0x0aab0000` + `0x2000`（8 KiB） | SCM/PAS 握手（`qcom,pil-tz-generic`） | `fdt:7326-7327` |
| Venus 固件 staging | `0x86e00000` + `0x500000`（5 MiB，`no-map`） | PAS 9 镜像落点 | `fdt:39593-39597` |
| apps SMMU | `0x15000000` + `0x100000`（+ TCU `0x15182000`+`0x20`） | stage-1 翻译，venus_ns SID `0x2100` | `fdt:11848-11851` |

板级落点：[`dts/dagu.dts:54`](../../../dts/dagu.dts)（carveout）、
[`:131`](../../../dts/dagu.dts)（videocc）、[`:156`](../../../dts/dagu.dts)（vidc）、
[`:182`](../../../dts/dagu.dts)（venus PAS）。四个节点**全部 `status = "disabled"`**，
所以 ADT/arm-io 结构、现有节点、上电行为**零变化**（`dtc` 1.8.1 编译零告警，见 PLAN §5）。

> ⚠ 结构事实：`0x86e00000` 落在 stock bank 0（`0x80000000 + 0x3bb00000`），
> 而本板 `memory@c0000000` 只声明 bank 1。这与 GPU 完全同构——
> `A650Zap.cpp:37` 的 `kZapPhys = 0x8681a000` 也是 bank 0 的 `pil_gpu_region`，
> 照样直接按物理地址写。⇒ carveout 是**记录**，不是分配器输入；谁都不许从这里 `alloc`。
> 推论：SMMU stage-1 的 IOVA 必须落在 **32-bit 窗口**内（XNU bank 1 在 `0xc0000000..0x280000000`，
> 6 GiB 窗口），否则固件 DMA 会被 >4 GiB 地址截断。

### 2.2 上电顺序：总线 → GDSC → AXI 复位 → 时钟（顺序不可换）

原厂顺序在 `vidc/hfi_common.c:4298`（`__venus_power_on`），四步严格串行：

```
1) __vote_buses(INT_MAX, INT_MAX)              // 先给总线投票，再给电
2) __enable_regulators()                       // GDSC，顺序 = DT -supply 属性顺序
3) reset_ahb2axi_bridge()                      // assert 全部 reset → 150~250 µs → deassert
4) __prepare_enable_clks() → __scale_clocks()  // 开时钟并选频
```

**GDSC 顺序是被 DT 属性顺序决定的**，不是驱动写死：`vidc/msm_vidc_res_parse.c:511`
（`msm_vidc_load_regulator_table`）用 `for_each_property_of_node()` 扫所有 `*-supply` 属性，
`vidc/hfi_common.c:4058`（`__enable_regulators`）按表顺序 `regulator_enable()`。
stock DT 的属性顺序是：

| # | 属性 | phandle 节点 | 寄存器 | 语义 |
|---|---|---|---|---|
| 1 | `iris-ctl-supply` | `mvs0c_gdsc` | `0xabf0bf8` | 核心/-collar 域（`fdt:4094-4107`） |
| 2 | `vcodec-supply` | `mvs0_gdsc` | `0xabf0d18` | vcodec 域（`fdt:4077-4091`） |

⇒ **上电 `mvs0c` 先、`mvs0` 后；下电严格反序**（`hfi_common.c:4097`
`venus_hfi_for_each_regulator_reverse`）。搞反的典型症状是 `CTRL_STATUS` 的
`ERROR_STATUS` 读回 `0x4`（`invalid setting for UC_REGION`）——不是队列写错，是**域没起来**。
**实现位置**：`core/Iris2Power.cpp`（v129 真机验证顺序正确）。

复位两个、时钟三个（phandle 在本 stub 树里不存在，故只记名与号）：

| 类别 | 名字 | 引用 | 备注 |
|---|---|---|---|
| reset | `video_axi_reset` | gcc `0x2b` | AHB→AXI 桥，`hfi_common.c:3640` 统一 assert/deassert |
| reset | `video_core_reset` | videocc `0x02` | 核心复位 |
| clock | `gcc_video_axi0` | gcc `0xce` | AXI0，`qcom,clock-configs` 里为 `0x0`（不代理） |
| clock | `core_clk` | videocc `0x05` | 代理（`0x1`），`qcom,allowed-clock-rates` = `0xe4e1bff`(240 MHz) / `0x14257880`(338 MHz) / `0x15d0b780`(366 MHz) / `0x1a76e700`(444 MHz) |
| clock | `vcodec_clk` | videocc `0x02` | 代理（`0x1`） |

补充事实：`fdt:37594` 有 `qcom,reg-presets = <0xb0088 0x00>`——
即 **WRAPPER+0x88 复位值写 0**，上电后需重放（`hfi_common.c` 在 `power_on` 尾部
重放所有被 regulator 复位冲掉的寄存器）。

#### 2.2.1 总线投票与 OPP（v150–v151）

- **总线投票走共享层**：`package/soc/Qcom/rpmh/DaguRpmh`。APPS RSC DRV-2 只有 **2 个 Active TCS**
  （`qcom,tcs-config = <2 2 0 3 1 3 3 1>`）：USB（`package/drivers/Usb`）占 TCS 0、Audio（`package/drivers/Audio`）
  占 TCS 1，Video 再加一路就必须仲裁。
  `SendActive()` 在**两个 TCS 都忙时什么都不写**并返回 `-EBUSY`（200×10 µs 后放弃）——仲裁在共享层做，
  三个模块不各写一份，也不许把自己的槽号写死。
- **四档 VPU OPP**（`kona` 真值，`core/Iris2Power.h`）：`240 / 338 / 366 / 444 MHz`，每档带
  **双轨 ARC 电平**（`mmcx.lvl` + `mx.lvl`）与 `mvs0` 分频；`video.opp` 打印只读快照并支持手动切档。
- **自动升降频**：语义对齐开源 `kona` 的 `msm_vidc_calc_freq_iris2()`（`msm_vidc_clocks.c`）——
  按 `max(VPP, VSP, FW)` 估算所需周期（`kona` 常量：H.264/HEVC 解码 `vpp=200`、`vsp=25`、
  `fw=326389`、`fw_vpp=44156`），再**向上**落到四档之一。**不按分辨率拍脑袋**。

### 2.3 中断：GIC SPI 174 / INTID 206

- stock DT：`interrupts = <0x00 0xae 0x04>`（`fdt:37581`）⇒ `0xae = 174` 是 **SPI 号**，
  GIC INTID = 32 + 174 = **206**，触发类型 `4` = level-high。
- 本树 GIC 是 4-cell（`sm8250.dtsi:47` 的 `#interrupt-cells = <4>`），
  故 dagu.dts 写 `<0 0xae 4 0>`（[`dts/dagu.dts:159`](../../../dts/dagu.dts)）。
  **写成 stock 的 3-cell 会错位**，把第 4 个 cell 吃掉。
- 中断源与屏蔽在 WRAPPER 窗口（`vidc/hfi_iris2.c:72-83`）：
  - `WRAPPER_INTR_STATUS` = `0x0B000C`，`A2H_BMSK=0x4`（CPU）、`A2HWD_BMSK=0x8`（看门狗）
  - `WRAPPER_INTR_MASK` = `0x0B0010`，复位值 `0x1F6`（全屏蔽，`hfi_iris2.c:141-152`）
  - 应答：写 `CPU_CS_A2HSOFTINTCLR` = `0x0A001C` 写 `1`（`hfi_iris2.c:364-388`）
  - 主动敲门：写 `CPU_IC_SOFTINT` = `0x0A0150` 的 bit0（`hfi_iris2.c:313-317`）

**我们的 ISR 必须做的三件事**（顺序固定，照 GPU 的教训）：
1. 读 `0x0B000C` 取 status（同时判断 `0x4` / `0x8`，`0x8` 命中即看门狗）；
2. 写 `0x0A001C` = 1 应答（**只读不答会立刻风暴**）；
3. 唤醒 HFI 等待者。ISR 里**不打日志**（`kprintf` 抢自旋锁，与被打断的日志者互锁——
   `_work/index.md` 里 GPU M4-C 踩过这条）。
v129 真机：INTID 206 实收，`count == ack`，看门狗零。

### 2.4 `ucregion` 与 HFI 队列环

Venus 只认**物理地址**，全部队列必须放在一块连续的、**按 1 MiB 对齐**的
uncached 区（`ucregion`——实现用 **`Device-nGnRnE`** 映射，`core/Iris2Smmu.cpp`）里。
布局由固件侧定义，Host 只把基址/大小写进寄存器：

| 寄存器 | 偏移 | 写入值 |
|---|---|---|
| `UC_REGION_ADDR` | `0x0A0064` | `iface_q_table.align_device_addr`（低 32 位） |
| `UC_REGION_SIZE` | `0x0A0068` | `SHARED_QSIZE` |
| `QTBL_ADDR` | `0x0A0054` | 同 `UC_REGION_ADDR` |
| `QTBL_INFO` | `0x0A0050` | `0x01` |
| `SFR_ADDR` | `0x0A005C` | `sfr`（可选，0 则不写） |
| `MMAP_ADDR` | `0x0A0060` | `qdss`（可选） |
| `CPU_CS_VCICMDARG0/1` | `0x0A0024/0x0A0028` | 队列**虚拟**地址低/高 32 位（**仅调试用**） |

整段代码：`vidc/hfi_iris2.c:154-174`（`__setup_ucregion_memory_map_iris2`）。
注意 `VCICMDARG0/1` 只写 vaddr ——固件不读这两个寄存器，**别指望靠它们寻址**。
`SFR_ADDR` 在 v130 变成**必用**：`SYS_ERROR` 时从 SFR 窗口 dump 现场（见 §3.3）。

`SHARED_QSIZE` 的构成（`vidc/hfi_common.h:87-107`）：

```
SHARED_QSIZE = ALIGN(SFR(4K) + QUEUE + QDSS(4K), 1 MiB)
QUEUE        = ALIGN(QTBL_TABLE + QUEUE_SIZE * 3, 4K)          // 3 条队列
QTBL_TABLE   = sizeof(qtbl_header) + 3 * sizeof(qhdr)          // 头 + 3 个队列头
QUEUE_SIZE   = 1024 B(pkt) * 50(buf) * MAX_PARALLEL_CLNTS
```

- 队列**恒 3 条**：`CMDQ=0`（Host→FW）、`MSGQ=1`（FW→Host）、`DBGQ=2`（`hfi_common.h:34-37`）。
- 单包最大 `1024 B`（`vidc/vidc_hfi.h:366`），每队列 `50` 个槽（`hfi_common.h:38`）。
- `qtbl_version = 0`、`qtbl_qhdr0_offset`、`qhdr_status/qhdr_start_addr/qhdr_q_size/...`
  字段布局见 `hfi_common.h:47-70`。
- 实现：[`hfi/Iris2HfiQueue.cpp`](hfi/Iris2HfiQueue.cpp) / [`hfi/Iris2HfiPacket.cpp`](hfi/Iris2HfiPacket.cpp)。

**协议版本不写死**：IRIS2 没有固定的 HFI 协议号，版本是**从固件问出来的**——
`HFI_PROPERTY_SYS_IMAGE_VERSION`（`= HFI_PROPERTY_SYS_COMMON_START + 0x006`，域基址
`HFI_DOMAIN_BASE_COMMON`，`vidc/vidc_hfi_helper.h:19-27, 213`）。
⇒ M1 的"HFI 版本"判据 = **能取到 image version 字符串**，不是匹配某个常量。
启动命令是 `HFI_CMD_SYS_INIT`（`vidc_hfi_helper.h:798`）。

v129 真机实测值：`SYS_INIT_DONE` 在 **2 ms** 内到，`err=0`、`props=77`，
版本串 `"14:VIDEO.VPU.1.0-00113-PROD-1 … :CRM"`；随后 `SESSION_INIT_DONE sid=1 err=0`。
v130 起 `SYS_INIT_DONE` 里的 **`dec_codecs` / `enc_codecs` 位图必须解析并打印**（能力自证）。

### 2.5 固件启动（PAS 9）

| 项 | 值 | 证据 |
|---|---|---|
| PAS id | **9** | `fdt:7336`（`qcom,pas-id = <0x09>`） |
| 固件名 | `venus` | `fdt:7342` |
| 镜像落点 | `pil_video_region`（5 MiB） | `fdt:7343`（`memory-region = <0x9c>`） |
| 代理时钟 | `xo` / `core`（`0xbebc200`=200 MHz）/ `ahb`（`0xbebc200`） | `fdt:7331-7335` |
| 代理 timeout | `0x64` = 100 ms | `fdt:7341` |
| 代理 regulator | `vdd` → `mvs0c_gdsc`（phandle `0x9b`） | `fdt:7328` |
| 固件形态（本包） | `venus.mdt` + `b00..b10` + `b19` = **13 段，946,028 B** | [`firmware/`](firmware/) |

SCM 调用序列照搬已验证的 GPU 路径（`package/drivers/Adreno650/kernel/zap/A650Zap.cpp:230-290`）：

```
PAS_INIT_IMAGE(pas=9, 镜像元数据)  →  PAS_MEM_SETUP(pas=9, pa=0x86e00000, len)  →
PAS_AUTH_AND_RESET(pas=9)  →  轮询 CTRL_STATUS.PC_READY(0x100)
```

最后一步的落点写死在 `vidc/hfi_iris2.c:391-421`（`__boot_firmware_iris2`）：
`CTRL_INIT = 0x0A0048` 写 **bit0**（CVP 内部时再置 bit1）→ 轮询 `CTRL_STATUS = 0x0A004C`，
最多 5000 次 × 50–100 µs；命中 `(status & 0xfe) == 0x4` 即 `invalid setting for UC_REGION`（**ucregion 配错**）；
成功后在尾部使能中断：`CPU_CS_H2XSOFTINTEN = 0x0A0148` 写 `1`、
`CPU_CS_X2RPMh = 0x0A0168` 写 `0`。

实现：[`core/Iris2Pas.cpp`](core/Iris2Pas.cpp)（split `.mdt+.bXX` 与单文件 `.mbn` 双支持）
+ [`core/Iris2Device.cpp`](core/Iris2Device.cpp)（`CTRL_STATUS` 轮询 / SFR dump / HFI 会话状态机）。

### 2.6 SMMU：只碰非安全 SID

- `apps_smmu@15000000`：`#iommu-cells = <2>`（`fdt:11851`），`qcom,skip-init` + `use-3-lvl-tables`。
- Venus 侧有 4 个 stream 分组（`fdt:37627-37665` 区段），**我们只用第一组**：

| SID | 掩码 | 用途 | vmid | 决定 |
|---|---|---|---|---|
| `0x2100` | `0x400` | **`venus_ns`（非安全）** | — | ✅ **只用这一个**（真机 CB=71） |
| `0x2104` | `0x400` | secure（`iommu-vmid = 0x0b`） | 0x0b | ❌ 跳过 |
| `0x2101` | `0x404` | secure（`vmid = 0x09`） | 0x09 | ❌ 跳过 |
| `0x2103` | `0x400` | secure（`vmid = 0x0a`） | 0x0a | ❌ 跳过 |

⇒ **绝不碰 secure bank**：没有 TZ 授权，写进去只会拿到 SMMU fault 且**无法恢复**
（这也是 GPU 侧 `dpu-scanout` 当初栽过的坑：必须按**带掩码**匹配才能命中 ABL 预建的 SMR）。
`dpu-scanout=2` 的经验同样适用：**SID 匹配要带掩码 `0x402`/`0x400`，不要精确匹配**
（`_work/index.md` 里 DPU SID `0x0820` 的结论）。
实现：[`core/Iris2Smmu.cpp`](core/Iris2Smmu.cpp)（私有 translating CB + 32-bit IOVA 窗口）。

#### 2.6.1 容量、页表回收与黑洞页（v152 起）

| 项 | 值 | 说明 |
|---|---|---|
| `kMaxL3` | **1024** | 每张 L3 覆盖 2 MiB ⇒ 1 GiB IOVA；这是**并世上界**，不是寿命上界 |
| `kMaxMappings` | **512** | 一个 surface / BO 一条 |
| `kMaxDmaSlots` | **256** | 固件侧 DMA 槽 |
| `DummyPagePa` | **1 页 4 KB 常驻** | 零拷贝时把 IRIS2 `NV12_128` 尾部多出来的页映射到这一页（黑洞） |

`Unmap()` **必须回收空 L3**：v152 之前按「寿命上界」分配，第 4 路 4K 会话必然 `kErrTableFull`
（真机症状正是「前三路正常、第四路映射失败」）。回收后 L3 变成并发资源，多路 4K 才能稳定跑。

### 2.7 编解码能力矩阵（SM8250-AC IRIS2 × 21H461）

| 能力 | IRIS2 硬件/固件规格 | 21H461 映射与优先级 |
|---|---|---|
| **H.264** | 解 8K@30 / 4K@120；编码最高 **4K@60** | `AppleD5500`（`H264H8.videodecoder`）— **P0** |
| **HEVC / HEIC** | 解 8/10-bit 8K@30 / 4K@120；编码 4K@60 + HEIC grid（≤16384×16384） | 同 `AppleD5500`，`HEVCSupported=true` 门控 — **P0** |
| **VP9** | 解 8/10-bit（`vp9d` 出现在 `venus.b09` 串里），**无编码** | 21H461 无原生 VP9 HW 插件；需自建 decoder 挂 VT — **P2 可选**（`codec/VP9/`） |
| **VP8** | 解+编（解 ≤4K@120 / 编 ≤4K@60） | 无使用场景 — **P3 低优先** |
| **MPEG-2** | 解 1080p@30 | 不需要 — 不做 |
| **AV1** | **SM8250 无 AV1 硬件** | 21H461 用 `AV1SW.videodecoder` + Metal 软解 — 与我们无关 |
| **JPEG** | 不在 IRIS2 内；`cam_jpeg_enc@ac53000`（**仅编码**，`cam_smmu` SID `0x2040/0x2440`） | camera 域；CPU `AppleJPEG` 已够快 — **低优先** |

吞吐上限：`8192×4320`（8K）、`7,833,600` MB/s、最大码率 220 Mbps 解 / 160 Mbps 编。
`venus.b09` 对单 session 编码明确报 `"exceeds the maximum encoding capability of 4K60"`。
像素格式（`msm_vdec.c`/`msm_venc.c` + `venus.b09` 串双证）：**NV12 Linear**、NV21 Linear、**NV12 UBWC**、
**P010 Linear（10-bit）**、TP10、TP10 UBWC。

---

## 3. 数据通路：bitstream → Venus → NV12 → IOSurface → DPU

### 3.1 为什么选 **stateful**（而不是 stateless）

**Venus 固件自己管 DPB**（Decoded Picture Buffer）：参考帧列表、POC 重排、输出顺序
全部在固件内部完成。Host 侧只需要：

1. 把 **AVCC/HVCC**（长度前缀）转成 **Annex-B**（`00 00 00 01` 起始码）——
   已有实现 [`codec/AnnexBConverter.cpp`](codec/AnnexBConverter.cpp)；
2. 送 `HFI_CMD_SESSION_EMPTY_INPUT_BUFFER`，取 `FILL_OUTPUT_BUFFER` 完成事件；
3. 把输出 buffer 的 NV12 拷/寄到 `IOSurface`。

对比 stateless（DRM/v4l2-stateless 那套）：要把 SPS/PPS 解析、参考帧列表构造、
POC 计算、DPB 槽位管理全搬到 Host，**工作量差一个量级**，且每个 codec profile 都要重写一遍。
⇒ **stateful 是本项目的核心架构选择**，不是优化。

代价（必须知道）：固件状态机不透明，出错只能靠 HFI 事件码推断；
同一 session 的**输出顺序由固件决定**，Host 拿到的 `FILL_OUTPUT_BUFFER` 顺序
**不一定**是显示顺序（B 帧存在时）。若要强制输出顺序，参考 SM8550 `QcomIris` 的做法：
用 **`HFI_PROP_DECODE_ORDER_OUTPUT`**（`= 0x0300015b`，VDEC 域属性，
`refs/other/SM8550_UniXNU-sheng-UniXNU/drivers/QcomIris/src/IrisSession.c:30-32,57`）
向固件声明"按解码顺序输出"，把重排责任留在用户态。
**本板是否支持该属性必须先读 firmware caps 再设**，不能盲发。

### 3.2 输出格式：split-mode DPB + `COLOR_FMT_NV12_128` 线性 OPB

v129 真机确认：`HFI_BUFFER_OUTPUT` 在 SM8250-AC IRIS2 上**只接受 `NV12_UBWC`**；要拿到 DPU 能直扫的线性
NV12，必须走 **split mode**：

| 通道 | buffer 类型 | 格式 | 用途 |
|---|---|---|---|
| `HFI_BUFFER_OUTPUT` | DPB 参考帧 | **`NV12_UBWC`** | 固件内部参考帧池 |
| `HFI_BUFFER_OUTPUT2` | 显示/输出帧（线性 OPB） | **`COLOR_FMT_NV12_128`**（v152 起） | 交给 `IOSurface` / DPU |
| 属性 | `VDEC_MULTI_STREAM` 族 | — | 启用双输出流 |

**线性 OPB 的几何是 `NV12_128`，不是「随便一种线性 NV12」**（v152 定稿，`core/Iris2BufferCalc.h`）：

```
Y_STRIDE     = ALIGN(w, 128)
Y_SCANLINES  = ALIGN(h, 32)
UV_STRIDE    = ALIGN(w, 128)          /* 与 Y 同 stride */
UV_SCANLINES = ALIGN((h + 1) / 2, 16)
BUFFER_SIZE  = Y_STRIDE*Y_SCANLINES + UV_STRIDE*UV_SCANLINES
```

依据：`msm_media_info.h:835/927/973/1255`，且 `venus.b09` 校验 FTB `alloc_len >= VENUS_BUFFER_SIZE(NV12_128)`
——**短一字节就会被拒**。换格式必须整条链路一起换（`Iris2BufferCalc` / 零拷贝规划 / `IOSurface` 对账三处会一起动）。

- 线性 `NV12` 是 M4 的目标格式：DPU 直扫 + `IOSurface` `420v`/`420f` 描述天然匹配；
- **10-bit 在 `AppleD5500` 路径不可达**（21H461 `H264H8` 的 10-bit 枚举字段只清零、`SetProperty` 写死 `'420v'`）
  ⇒ 若要做 10-bit，只能随 M5 的 paravirt（§3.7）；
- 分辨率上限按 SKU：`kona_capabilities`（`vidc/msm_vidc_platform.c:794`）；8K 只对 HEVC decode 有条件支持，
  **不要按 8K 设计 buffer 池**；
- **硬件最小分辨率 `96×96`**（不是 `64×64`），低于此触发 `error 0x1008`。

### 3.3 内部缓冲：Host 侧计算（不发 `BUFFER_REQUIREMENTS`）

v129 真机确认：对 SM8250 IRIS2 发 `HFI_CMD_GET_PROPERTY(HFI_PROPERTY_PARAM_BUFFER_REQUIREMENTS)`
会触发 **`SYS_ERROR 0xdeadbead`**（固件直接挂掉，只能重启链路）。⇒ 内部缓冲由 **Host 侧计算并分配**：

| 缓冲 | 对齐 | 说明 |
|---|---|---|
| `HFI_BUFFER_INTERNAL_SCRATCH` | 4 KiB | 最坏情况下解码器单帧工作区 |
| `HFI_BUFFER_INTERNAL_SCRATCH_1` | 4 KiB | 第二块工作区（并行度相关） |
| `HFI_BUFFER_INTERNAL_PERSIST_1` | 4 KiB | 会话持久区（跨帧存活） |

计算逻辑集中在 `core/Iris2BufferCalc.{h,cpp}`（纯函数，host 可单测）。
`FRAME_SIZE` 属性作用于 **`HFI_BUFFER_INPUT`**（不是 OUTPUT）；**解码器不发 `CONFIG_FRAME_RATE`**（仅编码器有效）。

**外部 OPB 模式**（`SetExternalOpbMode(true)`，M4 起默认）：零拷贝时线性 OPB 不再占内部缓冲，而是
**`IOSurface` 的物理页**（经 SMMU 直连）。固件仍按「声明的个数」收 FTB，所以实现是
**声明 8 个 / 实际分配 1 个**——`FILL_OUTPUT_BUFFER` 照样每帧到，像素已落在 surface 里，
`external FBD` 只更新记录、不外借缓冲，`releaseBuffer` 的掩码也保持干净。

### 3.4 NV12 → `IOSurface`：**seed 必须递增**（M4 已实现）

铁证在用户态 Metal 桥里：

```objc
// drivers/AdrenoMetal/OfflineMetalFrontend.mm:311
if (self.surfaceSeedValid && seed == self.surfaceSeed) return;   // ← 早退！
```

`uploadSurface` 用 `IOSurfaceLock` 拿到的 **seed** 做脏判据：**seed 没变就整帧跳过上传**。
⇒ 把像素写进 `IOSurface` 之后**只写像素不改 seed 等于什么都没做**：DPU 扫到的还是上一帧，
表现为「视频卡住但解码器在跑」。

落地三条（实现见 `services/DaguVideoSurface.cpp` 的 `MarkDirty()` 与 `AppleD5500Core.cpp` 的交付段）：

1. **写前** `device_lock`（`IOSurfaceLock` 语义）取 seed；
2. **写完** `device_unlock` ⇒ 内核推进 seed。**零拷贝（IRIS2 DMA 直写 surface 页）与回拷（内部 OPB → surface）
   两条路径都必须刷**，缺一条就是「有些帧能上、有些帧卡」；
3. **缓存维护**：surface 页是否可缓存**不能假设**。v152 无条件 `dc civac`（每面 ~4.5 ms）；
   v153 起 `MapSurfaceIovaThunk` 逐 4 KB 页探 `pmap_cache_attributes`，**全页 `VM_MEM_NOT_CACHEABLE` 才跳过**，
   任一页判定不了就照旧刷（**fail-closed**；`dagu-video-invclean-gate=0` 强制回到无条件刷）。
   真机 70 面里 45 面能跳过，未跳过的 25 面实锤 `attr=0x2`（cacheable，本来就该刷）。

4. 真正的 YCbCr→RGB 转换由 `NativeMetalYCbCr.rs` 的 compute kernel 做（`shaders/ycbcr_convert.ll` → AIR，
   见该文件 `YCBCR_CONVERT_AIR`），它**有并发上限**：`MAX_IN_FLIGHT_YCBCR = 3`（`NativeMetalYCbCr.rs:20`）
   ⇒ 突发 4K 播放时最多 3 个全帧 backing 在飞，解码侧**不能假设 surface 一写就能立刻被消费**，要按 fence 排队。

seed 来源链：`NativeBridgeMetalFrontend.mm:1813`（`surfaceSeed()`）→ `:1480`
（`nmb_buffer_set_surface_seed_source`），即 KMD 侧向桥注册「往哪儿读 seed」。我们的服务必须让这条链**读到真值**。

### 3.5 上屏：`dpu-scanout=2`

- `board.toml:183` 已是 `"dpu-scanout=2"` ⇒ DPU **直接扫合成器的 `IOSurface`**
  （display bank 的 stage 1 窗口），不做每帧 CPU 拷贝。
- 当前 `board.toml:172` 是 `"vsync=60"` + `:173` `"vsync-fixed=1"`。
  **面板原生 120 Hz**（`modules/display/notes.md` §2.5 已勘正），
  ⇒ 视频上屏链路在 60 Hz 策略下工作，M4 验收后若要 24/30 fps 内容无 3:2 抖动，
  需要回到 120 Hz 或做帧率匹配。**这是策略值，不是硬件限制**。
- 判据（沿用显示子系统）：`disp_dir == disp_ret` 1:1 增长 + `dpu_state = 0x80000004`。

---

### 3.6 零拷贝数据面（M4 / M4.5）

```
AppleD5500Client ──MapPixelBuffer(slot, surfaceID)──▶ DaguVideoSurface（13 符号绑定 + 8 B 序言校验）
        │                                                     │
        │                                        PlanZeroCopyNv12_128（6 条规则）
        │                                                     │ eligible
        ▼                                                     ▼
  DecodeFrame ──sel0 传 coded 尺寸──▶ Iris2Session ──▶ SMMU: 真页 + DummyPage 黑洞页
        │                                                     │
        └── 交付: MarkDirty(seed) + sendAsyncResult64(args[2]=rec_slot) + 0x410 记录镜像
```

- **规划失败就回退**：任一规则不满足 ⇒ 整帧走「内部 OPB + 回拷」，不猜、不部分映射
  （`PlanZeroCopyNv12_128` 返回 `eligible=false`，调用方据此回退）；
- **多会话**：`Iris2Session sessions[6]` + 单调 `next_sid`，完成事件按 `r.sid` 严格路由（不能按到达顺序猜）；
- **锁面**：`OpenSession` 分两阶段（`OpenBegin`/`StageSessionBuffers` 锁外分配 ~220 MB，
  `OpenFinish`/`CommitSessionBuffers` 持锁只做 HFI + SMMU）；`MapSurfaceIovaThunk` 只让 `MapExternalPages` 持锁；
- **判据**：`venus zc: hits=<n>/<n> copy=0/0us err=0` 与 `venus perf: map_avg=… map_max=… tot_max=…`。

### 3.7 编码数据面（M5.0/M5.1 已实现，v155–v159）

> M5.0 的 HFI/缓冲细节见源码实证规范 [`m5-iris2-encode-spec.md`](../../../_work/modules/video/m5-iris2-encode-spec.md)：
> **编码与解码共用同一套 HFI id 空间与包布局**（单张 `HFI_PACKETIZATION_4XX` 表），差别只在 domain/codec
> 字段与「用哪条缓冲变体」。

```
App（VideoToolbox encoder） → videocodecd → AppleVideoToolboxParavirtualizationDriver（内置，无版本门控）
       └─ ...UserClient（,ver=3） → 【我们的 VtParavirt 服务】→ IRIS2 venc（enc=0xb002，H.264/HEVC ≤ 4K@60）
```

为什么走这条路（21H461 调研的三条硬事实，不是偏好）：

1. `VideoToolbox` 自带 paravirt 前端，**编码侧不需要同名接管**（与解码侧正相反）；
2. `videocodecd` 只授权 **paravirt UserClient**，**没有** `AppleAVE2Driver` 的 UC 授权 ⇒ AVE2 路线打不开；
3. `encs` 协议版本 **`,ver=3`**；SM8250 `enc=0xb002`，H.264/HEVC 编码至 4K@60。

落地形态（实现细节见 `services/`，真机矩阵见 `PLAN.md` §2.7.1）：

| 单元 | 职责 | 依赖 |
|---|---|---|
| `VtParavirtWire` | `vtpv` 48 B 头 / `para` TLV / bplist 读写 / AVCC-HVCC / `Eemt` 0x10 分片 + `,sbf` 原子树 | 仅 `types.h`，零 IOKit |
| `VtParavirtCore` | 纯 C++ 状态机（`encs/decs/+enc/eset/ecop/esup/esta/epfr/efrm/ecfr/einv/-enc/Bye!`），硬件经 **`VtParavirtHostOps`** 纯 POD 函数指针表注入；`sizeof ≈ 25 KiB` → `IOMalloc()`（避开 XNU 16 KiB 类体/栈预算），零 STL/异常/RTTI/静态构造器 | `VtParavirtWire` |
| `VtParavirtService` | IOKit 壳：两个 `OSMetaClass`、**5 selector**（0 buffers→{capacity,sendVA,queueVA}／1,2 register,deregister UUID／3 message／4 drained）、`IOSharedDataQueue` 256 KiB、`IOSurface → NV12` 视图、OPP 升档 | IOKit + `AppleD5500.h` 的 `dagu_video_hw_lock()` |

要点（踩过的坑，改这里前先读）：

- **锁**：`client lock_ → dagu_video_hw_lock()`，绝不可反序；编解码共用同一把硬件锁（一个 HFI 队列对、一套 SMMU、一个 OPP 域）；
- **首帧握手**：H.264 的 `configureCompressionSession` 不预热，首个 `efrm` 前会懒发 **`epfr`**——必须回 `,err=0`（失效会话 `-12903`），否则首帧被跳过（v159 根因，只有 H.264 会丢 `ts=0`）；
- **属性白名单**：guest 只发 `esup` 里列出的键（其余本地回 `-12900`），所以 `esup` 必须覆盖全部要接的属性（v158 起 10 键）；
- **异步输出**：`efrm` 同步回 `,err`+`,inf=1`，码流走 `Eemt`（异步、可分片）——guest 对 `Eemt` 的应答计入 `eemt_rep`，是「码流到底进没进解码器」的直接证据；
- **日志分级**：逐属性（`eset`/`ecop`）、逐帧（`efrm #n`）、逐应答（`guest-reply`）是 `DEBUG`（`Iris2Device::LogDebug()`，仅 `dagu-video` bit2 打印）；`enc_open`/`enc_close`/`-enc`/`ecfr`/`einv` 与所有 drop/失败是 `INFO`。

**10-bit 编码**若要做，也只能随这条通路（解码侧 `AppleD5500` 的 10-bit 已定论不可达）。

---

## 4. 目录与分层

### 4.1 媒体域目录（`package/drivers/{Audio,Video}`）

```
package/drivers/
├── Audio/              DaguAudio 全栈（amp/ board/ dsp/ ipc/ kernel/ usb/ userland/ tests/；
│                       用户态 HAL 在 userland/，内核服务在 kernel/）
└── Video/              本包
    ├── core/           硬件与调度层：Iris2Power / Iris2Pas / Iris2Smmu / Iris2BufferCalc
    │                   / Iris2Device / Iris2SessionRunner / DaguVideoEntry
    │                   （PAS 9、GDSC/时钟/复位/OPP、寄存器、INTID 206、SMMU stage-1 SID 0x2100、
    │                    cache 维护、HFI 会话状态机、多会话路由、控制台命令）
    ├── hfi/            HFI 协议层：Iris2HfiPacket（包编解码）/ Iris2HfiQueue（队列环、
    │                   CMDQ0/MSGQ1/DBGQ2、50 槽、回绕）；纯逻辑、无 IOKit 依赖
    ├── codec/          AnnexBConverter.*（AVCC/HVCC → Annex-B，按 NAL 长度切片）
    │                   SpsParser.* / VideoCodecCaps.h（真实码流准入：8-bit 4:2:0 ≤ 4K@60）
    │                   H264/（内置 I_PCM 自测流）HEVC/（hvcC、内部缓冲）VP9/（可选 P2）
    ├── services/       IOKit 服务层：AppleD5500 / AppleD5500Core / DaguVideoSurface
    │                   （8 selector 派发、IOSurface 绑定与零拷贝规划、异步完成）
    │                   + M5.1 VtParavirt{Wire,Core,Service}（,ver=3 编码：线格式 / 状态机 / 5 selector）
    ├── include/        跨层契约与常量：AppleD5500Abi.h（8 selector POD + static_assert）
    │                   / Iris2Regs.h / Iris2HfiTypes.h / Iris2FirmwareBlob.h
    ├── firmware/       venus 固件 13 段（946,028 B，`.gitignore` 全忽略 + README）
    └── tests/          host 单测 12 套 / 11,049 checks（selector 尺寸与偏移、Annex-B、SPS 准入、
                        队列回绕、bringup 状态机、session、零拷贝规划、surface 绑定、console、
                        `vtpv` 线格式与编码状态机）
```

`Camera/` **暂不创建**：camera 域（`cam_jpeg_enc` 等）当前无代码，等真正动工再开目录。

### 4.2 分层铁律（与 `package/drivers/Adreno650` 同构，别自创）

1. **`include/` 只放 POD 与常量**，零静态构造器，可被 host 测试单独编译；
2. **`hfi/` 与 `codec/` 不 include 任何 IOKit 头**——这是 host 单测能跑的前提；
3. **`core/` 不 include `services/`**，只能反向；
4. `tests/` 只依赖 `include/ hfi/ codec/` 三块 + 一个 kernel stub 目录
   （照抄 `QcomIris/tests/kernel-stub/` 的做法）；
5. 日志一律 `LOG_VERBOSE/DEBUG/INFO/WARN/ERROR/ALWAYS(TAG, SUB, …)`，先到
   `DebugTags.def` 注册；**禁止裸 `kprintf`**。

### 4.3 编码规范（`AGENTS.md` §3.1 强制）

- **类型一律取 [`package/core/Common/types.h`](../../core/Common/types.h)**：`UINT8/UINT16/UINT32/UINT64`、
  `INT32`、`BOOL`、`VOID`、`CHAR8`、`ADDRESS`；**不手写裸 `uint*_t`/`int*_t`/`size_t`**。
  例外只有 IOKit 虚函数覆盖与 `extern "C"` XNU 签名，且必须就近注释。
- **freestanding C++17**：零 STL、零异常、零 RTTI、**零静态构造器**
  （host 单测以静态断言把关，1,667 checks 全绿 + ASan/UBSan 全过是基线）。
- 日志分级瘦身：`INFO` 极简 / `DEBUG` 细节 / `VERBOSE` 高频。Video 包当前用自带 sink 的两个入口
  实现同一口径：`Iris2Device::Log()` = INFO（始终打印，只放启动/会话里程碑与错误）、
  `Iris2Device::LogDebug()` = DEBUG（仅 `dagu-video=<mask>` bit2 打印）。逐属性/逐帧/逐应答的协议追踪
  一律走 DEBUG（`services/VtParavirtService.cpp` 的 `CoreLogThunk` 按前缀分级）；HFI 包级追踪仍是 bit2。

### 4.4 构建（`scripts/dagu/`）

| 脚本 | 作用 |
|---|---|
| **`dagu-media-video.py`**（原 `dagu-video.py`） | 视频内核包：汇编 `core/ hfi/ codec/ include/`，扫描 `firmware/*.mdt+*.bNN` 生成 `DaguVideoFirmwareBlob.S`（`g_dagu_video_fw_segments[]` / `g_dagu_video_fw_segment_count`，无固件时空表），产出 `libVideo.a` |
| **`package/drivers/Video/build.mk`**（已于 2026-12-16 合并旧 `dagu-media-video-service.py`） | 接入 `scripts/dagu/dagu.mk` 调 `scripts/dagu/dagu-media-video.py` 产出单一 `libVideo.a`；通过 `scripts/dagu/macho_gate.py` 逐 TU 断言硬件层 0 静态构造器、服务层 2 TU（`AppleD5500.o` + `VtParavirtService.o`）恰 2 条（16 B） |
| `package/drivers/Audio/build.mk` | 音频包主构建（内核服务 `kernel/DaguAudioService.cpp` 等，经 `scripts/dagu/dagu.mk`） |
| `scripts/dagu/userland/build-dagu-media-audio-hal.py` | 音频 HAL 用户态组件（`DaguAudio.driver` + CDHash/trust 清单） |

产物：`libDaguVideo.a`（**2,650,704 B / 15 成员 / 0 静态构造器**）+ `libDaguVideoService.a`
（**2 成员**：`AppleD5500.o` + `VtParavirtService.o`，各带自己的 `__GLOBAL__sub_I_<file>.cpp`，合计 16 B），
两者强符号链进 `kernel.macho`。
媒体域脚本命名统一 `dagu-media-<domain>[-<component>].py`。

---

## 5. 判据与观测（逐条可判读）

| 阶段 | 必须打印出来的一行 | 通过条件 |
|---|---|---|
| M1 电源 | `venus gdsc: mvs0c=on mvs0=on order=ok` | 两个 GDSC 读回 on，顺序正确 |
| M1 固件 | `venus pas: init=0 setup=0 auth=0 pc_ready=1 ms=<n>` | 三个 rc 全 0 且 `pc_ready=1`（真机 ✅） |
| M1 队列 | `venus ucregion: base=0x… size=0x… qtbl=0x1 nq=3` | `size` ≥ `SHARED_QSIZE`，`base` 1 MiB 对齐（真机 ✅） |
| M1 中断 | `venus irq: attached=206 masked=1` | INTID 206 挂上，A2HCPU/A2HWD 已清（真机 ✅） |
| M1 SMMU | `venus smmu: sid=0x2100 cb=<n> fault=0` | `fault=0`，无 `gfsr` 增量（真机 CB=71 ✅） |
| M1 SYS_INIT | `venus hfi: sys_init=0 err=0 props=77 ms=2 version="…"` | `err=0` + 取到 image version 字符串（真机 ✅） |
| M1 自测 | `venus selftest: 128x128 h264 ipcm first=ok nonzero=1` | 输出真实非零像素帧，`fault=0`、`wd=0`（v130） |
| M2 发布 | `venus publish: service=AppleD5500 userclient=1 order=pre-mediaplaybackd` | 服务在 IORegistry 且**早于 `mediaplaybackd`**（真机 ✅） |
| M2 绑定 | `venus surface: iosurface=13/13 prologue=ok` | 13 条符号全部 8 B 序言校验通过（真机 ✅） |
| M2 会话 | `venus sess: id=1 codec=h264 w=1920 h=1080 dpb=<n> rc=0` | 会话建立成功（`SYS_INIT_DONE` 侧 `sid=1` 已 ✅） |
| M2 能力 | `venus caps: dec=0x… enc=0x… dpb=<n> decode_order=<0/1>` | `dec_codecs` 含 H.264+HEVC 位；`decode_order` 有明确结论 |
| M3 准入 | `venus caps: h264=8bit420:4k60 hevc=8bit420:4k60` | 真实 SPS 过门禁；10-bit/8K 拒回软解（真机 ✅） |
| M3 调频 | `venus opp: cur=<MHz> mmcx=<lvl> mx=<lvl> auto=1` | 落在四档之一、双轨电平已投（真机 ✅） |
| M3 解码 | `venus dec: in=… out=… eos=0 err=0x0` | 首帧输出，`err=0` |
| M3 中断 | `venus irq: count=<n> ack=<n> wd=0 spur=0` | `count == ack`、`wd=0`（看门狗零） |
| M4 零拷贝 | `venus zc: hits=<n>/<n> (100%) copy=0/0us err=0` | 100% 帧零拷贝、零回拷、零错（v152：1798/1798 ✅） |
| M4 上屏 | `venus out: seed=<n> civac=1 disp_dir=… disp_ret=…` | seed 单调递增、`disp_dir == disp_ret` |
| M4.5 会话 | `venus sess: opens=<n> peak=<n> stray=0 mapped=0` | 多会话无串号、无残留映射（v154：`opens=14 peak=3` ✅） |
| M4.5 性能 | `venus perf: map_avg=<ms> map_max=<ms> tot_max=<ms>` | v154：`map` 均值 66.0→11.0 ms、峰值 1038.6→184.4 ms ✅ |

### 5.1 反面判据（出现即定位方向）

- `CTRL_STATUS & 0xfe == 0x4` ⇒ **ucregion 配错**（地址/大小/QTBL_INFO），不是队列内容问题；
- `WRAPPER_INTR_STATUS` 的 `0x8` 置位 ⇒ **看门狗**（固件挂死），先查 HFI 包长/属性 id；
- 中断 `count` 涨但 `ack` 不涨 ⇒ **应答寄存器写错**（必须写 `0x0A001C`，不是清 STATUS）；
- 画面卡住但 `venus dec` 在跑 ⇒ **`IOSurface` seed 没递增**（§3.4）；
- SMMU `fault` 连续涨 ⇒ 用了 secure SID，或 stage-1 表没覆盖固件 DMA 范围；
- `SYS_ERROR 0xdeadbead` ⇒ 发了 `GET_PROPERTY(BUFFER_REQUIREMENTS)`（§3.3），**必须 dump SFR**；
- `error 0x1008` 于 `ConfigureDecode` ⇒ 分辨率低于 **96×96**；
- 单 `OUTPUT` 发线性 NV12 被拒 ⇒ 没走 split-mode（§3.2）。

---

## 6. 与其它子系统的交界

| 交界 | 我方责任 | 对方责任 |
|---|---|---|
| `package/drivers/Audio` | 不共享代码；共享 `scripts/dagu/dagu-media-*.py` 命名与构建约定 | 真机 bringup 调试手法（USB CDC 命令、host 单测骨架） |
| `package/soc/Qcom/rpmh/DaguRpmh`（Audio / USB 共用） | 共享 RSC **双 Active TCS 仲裁**；全忙时**不写**并返回 `-EBUSY` | 各自投票时让出/复用同一个 TCS 槽，**不要把自己的槽号写死** |
| `package/drivers/Adreno650` | 复用 PAS 调用封装思路与 `.incbin` 嵌入法；**不共享代码** | 提供 `A650Zap.cpp` 的 SCM 调用样板 |
| `package/drivers/Display`（`dpu-scanout=2`） | 交出 NV12 `IOSurface` + fence | 直扫该 surface，`disp_dir == disp_ret` |
| Metal 桥（`drivers/AdrenoMetal/`，只读） | 递增 seed、刷 cache、按 fence 排队 | `NativeMetalYCbCr` 做 YCbCr→RGB（并发上限 3） |
| `NativeUfs`（SMMU 接管） | 只用 `0x2100` 非安全 SID | 已有 stage-1 抽象可复用，**不要另建第二套 SMMU** |
| 固件分区 | `proprietary-files.txt` 登记 | 提取 `venus.mdt/*.b0x`（已完成，13 段/946,028 B） |

---

## 7. 关键设计决策（摘要，完整理由见 `PLAN.md` §6）

| # | 决策 | 一句话理由 |
|---|---|---|
| D1 | **stateful 解码**（DPB 交固件） | stateless 要把 DPB/POC/参考帧列表全搬到 Host，差一个量级 |
| D2 | 解码：**同名 IOService 接管 `AppleD5500`**；编码：**paravirt** | 21H461 无 `AppleAVD`/`ParavirtDriver`；但编码方向的 paravirt entitlement 反而已存在 |
| D3 | DT **绝不写苹果式 compatible** | 会激活原生 kext 按苹果寄存器图硬访问我们的 MMIO ⇒ 硬故障 |
| D4 | 显示输出 **NV12 Linear**；DPB 参考帧 UBWC（split mode） | DPU/`IOSurface`/`YCbCr` 三侧天然匹配线性；UBWC 只是固件对 `OUTPUT` 的硬要求 |
| D7 | ~~统一媒体目录 `package/Media/{Audio,Video}/`~~（**2026-12-17 整仓重整后为 `package/drivers/{Audio,Video}/`**；本行保留作历史决策），不建 `Camera/` | 语义归口清晰；camera 无代码，空目录只误导 |
| D8 | 内部缓冲 `SCRATCH`/`SCRATCH_1`/`PERSIST_1` **Host 侧计算** | 固件以 `SYS_ERROR 0xdeadbead` 拒绝 `BUFFER_REQUIREMENTS` |
| D9 | HFI 队列用 **`Device-nGnRnE`** 映射 | 固件按物理地址直写，一致性交给映射属性 |
| D10 | 线性 OPB 用高通官方 **`COLOR_FMT_NV12_128`**，不自造几何 | 固件按 `VENUS_BUFFER_SIZE(NV12_128)` 校验 FTB，手写布局在 4K 上必被拒或撕裂 |
| D11 | 零拷贝走 **SMMU Dummy-Page**（尾部黑洞页 + 1 页常驻 4 KB），不满足 6 规则**整帧回退 memcpy** | `NV12_128` 尺寸恒 ≥ surface 可见区，用黑洞页补齐 IOVA 最省事；不猜、不部分映射，失败可回退 |
| D12 | 缓存维护 **fail-closed**：逐页探 `pmap_cache_attributes`，全页不可缓存才跳过 `dc civac` | 跳过是优化、刷是正确性；判定不了就必须刷（v154：70 面里 45 面真能跳过） |
| D13 | 编码走 **paravirt**，不上 `AppleAVE2Driver` | `videocodecd` 只授权 paravirt UC，AVE2 UC 无授权 ⇒ 打不开 |
| D14 | 服务层允许 **1 条静态构造器**，但必须独立归档 | IOKit 服务需要 C++ 静态初始化；与硬件层零构造器门禁分开管 |

---

## 8. 变更记录

> **历史路径口径**：下表条目里的旧包名/旧目录名（`Media/`、`Media/Video/`、顶层 `Video/`、`Common/`、
> `Common/DebugUtil/`、`_Qcom/`、`Board/dagu/`、`Display/`、`UsbDagu/`、`Audio/hal/`）与旧脚本/旧补丁名
> （`dagu-gpu-*.py`、`dagu-gpu-bringup-register.patch`、`dagu-video-register.patch`）都是**整仓重整前的口径**
> （文中标了「历史路径」的一律同此），仅用于追溯迁移与决策，不是现行落点。现行落点见 §4/§6：
> `package/drivers/{Adreno650,Audio,Video}`、`package/core/{Common,Board,SysHook}`、`package/soc/Qcom/`、
> `scripts/dagu/{macho_gate.py,userland/}`；早启补丁统一为 `patches/xnu/dagu-board-bsd-init.patch`。

| 日期 | 变更 |
|---|---|
| 2026-12-13 | **M0 建档**。① 21H461 链路与 `AppleD5500` 8-selector 契约落定（尺寸全量、`HEVCSupported` 门控、sel3/sel4 首 dword `< 0x81`（M2 更正：早期记为 `≥ 0x81`，方向反了）、sel7 异步、sel6 无调用点），并明确 **21H461 无 paravirt/AppleAVD** ⇒ 只能同名 IOService 接管；② IRIS2 硬件规范逐条取证：4 窗口 + 5 MiB carveout（`fdt:37580/3723/7327/39596/11848`）、GDSC 顺序由 DT `-supply` 属性序决定（`msm_vidc_res_parse.c:511` + `hfi_common.c:4058`，`mvs0c@0xabf0bf8` → `mvs0@0xabf0d18`）、上电四步不可换（`hfi_common.c:4298`）、IRQ SPI 174 ⇒ INTID 206（`fdt:37581`，level-high，4-cell）、ucregion 寄存器组（`hfi_iris2.c:154-174`）与 `SHARED_QSIZE` 构成（`hfi_common.h:87-107`）、HFI 版本从固件问（`HFI_PROPERTY_SYS_IMAGE_VERSION`）、PAS 9 全序列（`fdt:7336` + `hfi_iris2.c:391-421`）、venus_ns SID `0x2100` 且 3 个 secure SID 全部跳过；③ stateful 取舍 + `HFI_PROP_DECODE_ORDER_OUTPUT` 作为可选重排手段（须先读 caps）；④ NV12 Linear → `IOSurface` 的 **seed 递增铁证**（`OfflineMetalFrontend.mm:311` 早退）+ `dc civac` + YCbCr 并发上限 3（`NativeMetalYCbCr.rs:20`）；⑤ 目录与分层铁律；⑥ 判据表（每阶段一行实证日志）。 |
| 2026-12-13 | **v129 真机实测落档**。① §2.5 记录 PAS 9 实通与固件形态（13 段/946,028 B）；② §2.4 记录 `SYS_INIT_DONE` 2 ms / `err=0` / `props=77` / 版本串 `VIDEO.VPU.1.0-00113-PROD-1`、`SESSION_INIT_DONE sid=1`；③ §2.6 记录 `apps_smmu` 私有 translating **CB=71**（SID `0x2100`）；④ §2.3 记录 INTID 206 实收、`count==ack`；⑤ §5 判据表加"真机 ✅ / v130"状态列。 |
| 2026-12-13 | **v130 协议差异与目录/规范同步**。① 新增 §2.7 **编解码能力矩阵 × 21H461**（H.264/HEVC P0、VP9 P2、VP8 P3、MPEG-2 不做、AV1 无硬件、JPEG 属 camera 域）；② §3.2 重写为 **split-mode DPB**（`OUTPUT`=`NV12_UBWC` + `OUTPUT2`=线性 `NV12` + `VDEC_MULTI_STREAM`），并记录硬件最小分辨率 **96×96**；③ 新增 §3.3 **内部缓冲 Host 侧计算**（`SCRATCH`/`SCRATCH_1`/`PERSIST_1`，`core/Iris2BufferCalc.h`），记录 `BUFFER_REQUIREMENTS` 触发 `SYS_ERROR 0xdeadbead`、`FRAME_SIZE` 属 `HFI_BUFFER_INPUT`、解码器不发 `CONFIG_FRAME_RATE`、`SYS_ERROR` 必 dump SFR；④ §4 重写为统一媒体目录 **`package/Media/{Audio,Video}`** 与 `core/ hfi/ codec/ services/ include/ firmware/ tests/` 分层，新增 §4.3 **编码规范**（`package/core/Common/types.h` + freestanding C++17 + 零 STL/零静态构造器）与 §4.4 **构建脚本**（`dagu-media-video.py`，原 `dagu-video.py`）；⑤ 全量路径迁移到 `package/Media/Video/`（历史路径）、`kernel/` → `core/`；⑥ §7 新增关键决策摘要表（D1–D9）。 |
| 2026-12-13 | **M2 Wave-1 ABI 定稿（14 处逆向修正）**。① §1.2 全表按 21H461 实测重写：`+0x08` = `streamInitBytesAndNalLen`（低 24 位 ring 有效字节 / 高 8 位 NAL 长度前缀）、`+0x0C` = `nalLengthSize`、`+0xA0` = `ringSurfaceId`；`DestroyDecodeDeviceOut` 展开为副/主计数 + 两组 `u16[32]` 槽号；`DecodeFrameOut` 补 `+0x04` 副计数、`+0x90` 帧号回显、`+0x98` 次槽回显，并标注 `+0x9C` 是 `ringOffset` 而非 `IOSurface::seed`；`MapPixelBufferIn`/`UnmapPixelBufferIn` 首 dword 命名 `slot`，合法域 **`< 0x81`**（原记 `≥ 0x81` 是反的）；`sel6` = `GetSessionId`；`sel7` 出参必须是非 NULL 4 B。② 新增状态机 `0→1→2→3`（`sel7` 先于 `sel0`）与常量/错误码（`kMaxPoolSlots`/`kRingRecordCount`/`kRingRecordStride`/`kFpsMin`/`kFpsMax`/`kUserClientType`/`kEntitlementName`/`kErr*`）。③ `tests/test_d5500_annexb.cpp` 增加编译期 `static_assert` 与运行期常量/边界单测。 |
| 2026-12-13 | **M2 落地（v138–v145 真机）**。① 新增 §1.4「发布顺序 / `IOSurface` 绑定 / 异步完成」：`dagu-video=1` 下 `dagu_video_module_init()` 于 `bsd_init` 早期 bring-up 后调 `dagu_video_service_publish()`，`AppleD5500` 早于 `mediaplaybackd` 发布并与 Display 解耦；13 条 `IOSurface` 符号 8 B 序言校验绑定；`sel7` `setAsyncReference64` + 6 参数 `sendAsyncResult64`（`args[2]=0x410` 记录槽）；记录环 **63 槽**（非 2 的幂）；② §4.1/§4.4 增补 `services/` 层与 **`libDaguVideoService.a`** 双归档（硬件层 0 静态构造器、服务层 1 条，分别管）；③ §3.4 标注 seed 递增已实现（`MarkDirty()` 一对 lock/unlock）。 |
| 2026-12-13/14 | **M3 落地（v146–v151 真机）**。① 新增 §2.2.1「总线投票与 OPP」：共享 `DaguRpmh` 双 Active TCS 0/1 仲裁（全忙**不写**返回 `-EBUSY`）+ IRIS2 四档双轨 OPP `240/338/366/444 MHz`（`mmcx+mx`）+ `kona` `msm_vidc_calc_freq_iris2` 自动升降频；② §3.2 输出格式补 `MULTI_STREAM` 与能力边界；③ 真实 SPS 准入（`codec/SpsParser`、`VideoCodecCaps.h`）落进 §0 现状表；④ §3.2 记录 `venus.b09` 的 FTB 校验口径。 |
| 2026-12-14 | **M4 落地（v152 真机）**。① §3.2 重写为 **`COLOR_FMT_NV12_128`** 线性 OPB（`ALIGN(w,128)` / `ALIGN(h,32)` / `ALIGN((h+1)/2,16)`，依据 `msm_media_info.h:835/927/973/1255`）；② §3.3 增「外部 OPB 模式」（声明 8 / 实际分配 1）；③ §2.6.1 新增容量表（`kMaxL3=1024`、`kMaxMappings=512`、`kMaxDmaSlots=256`、`DummyPagePa` 1 页）与「`Unmap` 必须回收空 L3」；④ §3.4 重写为已实现口径（`MarkDirty()` 推进 seed、零拷贝/回拷两条路径都刷）；⑤ **10-bit 定论**：`H264H8` 10-bit 枚举字段只清零、`SetProperty` 写死 `'420v'` ⇒ `AppleD5500` 路径不可达。 |
| 2026-12-14 | **M4.5 落地（v153/v154 真机）+ M5 立项**。① 新增 §3.6「零拷贝数据面」（`PlanZeroCopyNv12_128` 6 规则、`sessions[6]`/`next_sid`/`r.sid` 路由、`OpenSession` 两阶段拆锁、`MapSurfaceIovaThunk` 只让 `MapExternalPages` 持锁）；② 新增 §3.7「编码数据面（M5 规划，尚未实现）」：paravirt 三条硬事实（`VideoToolbox` 内置前端无门控、`videocodecd` 仅授权 paravirt UC、`,ver=3` 与 `enc=0xb002` ≤4K@60）；③ §5 判据表补 M2 发布/绑定、M3 准入/调频、M4 零拷贝、M4.5 会话/性能共 7 行（全部真机 ✅）；④ §6 补 `DaguRpmh` 交界行；⑤ §7 补 D10–D14（`NV12_128`、Dummy-Page 零拷贝、fail-closed cache、paravirt 编码、服务层 1 条静态构造器）；⑥ §0 现状表与里程碑改为 M0–M4.5 ✅、M5 为下一焦点。 |
| 2026-12-15 | **M5.0/M5.1 落地（v155–v159 真机）**。① §0/§3.7 由「M5 规划」改为已实现口径：`VtParavirtWire`（`vtpv` 头/para/bplist/AVCC/`Eemt` 分片）、`VtParavirtCore`（纯 C++ 状态机 + `VtParavirtHostOps` POD 注入，~25 KiB 走 `IOMalloc`）、`VtParavirtService`（两个 `OSMetaClass` + 5 selector + 256 KiB `IOSharedDataQueue` + `IOSurface→NV12`），并与 `AppleD5500` 共用 `dagu_video_hw_lock()`（锁序 `client lock → hw lock`）；② §3.7 补「踩过的坑」：`epfr` 首帧握手（v159 根因）、`esup` 10 键白名单（漏列即本地 `-12900`）、`efrm` 同步回 `,err` + `Eemt` 异步出码流、日志分级；③ §4.1/§4.4 同步：服务归档由 1 TU 变 **2 TU / 2 条 `__mod_init_func`（16 B，逐 TU 断言）**，host 门禁 12 套 / 11,049 checks；④ §4.3 补 `Iris2Device::Log()`（INFO）/`LogDebug()`（DEBUG，`dagu-video` bit2）双入口口径；⑤ 真机矩阵（WebCodecs 10/10 零丢帧、长序列 90/90、`VtParavirt frames=504 err=0`）见 `PLAN.md` §2.7.1。 |
| 2026-12-16 | **目录与构建收口（`72b02b3`）**：由 `package/Media/Video/`（历史路径）迁回顶层 `Video/`（现 `package/drivers/Video/`），经 `package/drivers/Video/build.mk` + `dagu-media-video.py` 统一产出单一 `libVideo.a`（原 `dagu-media-video-service.py` 已删，硬件层 0 ctor / 服务层 2 ctor 逐 TU 门禁保留）。 |

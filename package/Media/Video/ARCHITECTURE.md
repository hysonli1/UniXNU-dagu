# package/Media/Video — 视频硬件编解码子系统架构（living）

> **计划与进度看 [`PLAN.md`](PLAN.md)**。本文件只讲架构：分层、契约、硬件规范、数据通路、判据。
> **本文是架构与硬件事实的单一事实来源**；改架构级内容（入口、协议、寄存器、模块边界、投递链）
> 时**直接改对应章节**并在 §8 变更记录留一行，不要往文末追加"补充说明"。
>
> 最后更新：**2026-12-13**（v129 真机链路实测定稿 + v130 协议差异收口 + 统一媒体目录/编码规范）。
> 本包位于统一媒体目录 **`package/Media/Video/`**；旧路径 `package/Video/` 已作废。

---

## 0. 现在在哪里（一页读懂）

**一句话**：目标是用 **Venus（IRIS2）真硬件**解码 H.264/HEVC，让 21H461 的
`VideoToolbox → H264H8.videodecoder → IOService("AppleD5500")` 这条**原封不动**的苹果栈落到我们的
`AppleD5500` 兼容服务上，输出 NV12 直扫进 `IOSurface`，由 DPU 零拷贝上屏。

**M0 完成文档 + 设备树骨架；M1 内核硬件骨架已完成并通过 v129 真机 bringup（PAS 9 + SMMU + 队列 + IRQ + `SYS_INIT`）；
当前 v130 收口 `ConfigureDecode()` 的 5 处 IRIS2 协议差异，以打出第一帧真实硬解像素。**

| 层 | 现状 | 依据 |
|---|---|---|
| 用户态苹果栈（`videocodecd`/`H264H8.videodecoder`） | ✅ 契约已逐字节定死（8 selector） | [`include/AppleD5500Abi.h`](include/AppleD5500Abi.h) 全文 |
| Annex-B 转换（AVCC/HVCC → 起始码） | ✅ 代码 + host 测试在 | [`codec/AnnexBConverter.cpp`](codec/AnnexBConverter.cpp)、[`tests/test_d5500_annexb.cpp`](tests/test_d5500_annexb.cpp) |
| Venus 硬件规范（寄存器/时钟/GDSC/IRQ/SMMU） | ✅ 逐条取证（见 §2） | 原厂 `hfi_iris2.c` + stock DT |
| 设备树骨架 | ✅ 4 个节点入树，**全 disabled**，`dtc` 零告警 | [`dts/dagu.dts:54`](../../../dts/dagu.dts)、[`:119`](../../../dts/dagu.dts) |
| 固件（`venus.mdt`/`.b0x`） | ✅ **13 段入库**（946,028 B），`.gitignore` 护栏 | [`firmware/README.md`](firmware/README.md) |
| 电源/PAS/SMMU/IRQ/队列 | ✅ 真机通：GDSC `mvs0c→mvs0`、CB=71、INTID 206、`Device-nGnRnE` | [`core/`](core/) |
| HFI `SYS_INIT` + session | 🟢 真机通（`props=77`，`sid=1`）；caps 位图 v130 解析 | [`hfi/`](hfi/)、[`core/Iris2Device.cpp`](core/Iris2Device.cpp) |
| 解码首帧自测 | 🟡 v130 修 `ConfigureDecode()` 5 处协议差异 | [`codec/H264/Iris2SelfTest.cpp`](codec/H264/Iris2SelfTest.cpp) |
| NV12 → IOSurface → DPU 直扫 | ❌ 未开工（M4） | 前置已具备：`dpu-scanout=2` 已在跑 |

**里程碑**：M0 ✅ Done ｜ M1 🟡 In Progress（v130 closing）｜ M2 `AppleD5500` ｜ M3 H.264+HEVC decode ｜
M4 `IOSurface`+seed+DPU scanout ｜ M4.5 10-bit HDR/UBWC/长稳 ｜ M5 Hardware Encode（`VtParavirt`）+ 可选 VP9。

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
| 0 | `CreateDecodeDevice` | `0x110` | `0x48` | 建解码设备；`+0x00` width、`+0x04` height（16 对齐）、`+0x08` surfaceSize、`+0x0C` ioSurfaceId、`+0x10` codecType（`u8`）；出参 `+0x08` = `sessionId` |
| 1 | `DestroyDecodeDevice` | `0x004` | `0x084` | 拆设备；出参 0x84 里只有前段被读 |
| 2 | `DecodeFrame` | `0x858` | `0x410` | 送一帧 + 取回 0x410 字节完成记录数组 |
| 3 | `MapPixelBuffer` | `0x008` | `0x004` | 映射像素缓冲；**入参首 dword 必须 ≥ `0x81`**（不满足即拒） |
| 4 | `UnmapPixelBuffer` | `0x004` | `0x004` | 解映射；同上首 dword 下界约束 |
| 5 | `SetCryptSession` | `0x018` | `0x004` | 加密会话（未启用时也是合法 no-op） |
| 6 | 保留 | `0x004` | `0x004` | **用户态无调用点**，实现为纯 no-op 即可 |
| 7 | `SetCallback` | `0x010` | `0x004` | **异步**：`IOConnectCallAsyncMethod(conn, 7, wakePort, reference[8], 8, NULL, 0, &in, 0x10, NULL, NULL, cb, refCon)` |

证据链（可复核）：

- **用户态侧**：`H264H8.videodecoder`（arm64 dylib，符号未去）。每条 `bl _IOConnectCallStructMethod`
  前紧邻的 `w3`（inputStructCnt）与出参 size 存储直接读出字节数。
- **内核侧**：`D5500_dc.bin` 的 `__DATA_CONST+0xfe0` 处 8 × `IOExternalMethodDispatch`
  （每条 `0x18` 字节：`action` + `checkScalarInputCount` + `checkStructureInputSize` +
  `checkScalarOutputCount` + `checkStructureOutputSize`），8 条与用户态**逐字节一致**。
- 落盘形态：枚举 + 派发表 + 每个结构体带 `static_assert(sizeof)` 与关键 `offsetof`
  （[`include/AppleD5500Abi.h:85-96`](include/AppleD5500Abi.h)），`tests/` 另有独立运行期校验。

**诚实性约定（必须继续遵守）**：凡语义被数据流证明的字段用语义名（`width` / `sessionId` /
`surfaceSize`），注释写明它来自哪个 `ctx+N` 偏移或哪个实参；凡语义未被证明的一律叫
`field_XXX` / `reserved_XXX`，**不猜名字、不编含义**。这条约定的代价是头文件看着"半成品"，
收益是**不会把错误语义固化进 ABI**——后者会让 M2 的调试变成猜谜。

`kDispatchTable` 里 `scalarInputCount` / `scalarOutputCount` **恒 0**：全部参数走 structure 通道。
⇒ 我们的 `externalMethod()` 实现里 `checkScalarInputCount == 0` 必须成立，否则派发层先拒。

### 1.3 为什么 DT 里绝不能出现苹果式 compatible

`AppleD5500` kext 的 `::start()` 会按 Apple 硬件属性（`vxd,*` 一类）匹配节点并
**按苹果寄存器图直接访问 MMIO**。若我们在 `dts/dagu.dts` 给它一个 `vxd,s5l8920x` 之类的 compatible，
原生 kext 会抢到**我们的** `vidc@aa00000` 窗口并用错的偏移读写 ⇒ 立即硬故障。

因此路线是：**DT 只描述高通硬件（`qcom,msm-vidc`/`qcom,kona-vidc`），
由我们的原生服务自己 `registerService()` 发布 IOService 名 `"AppleD5500"`**
（或接管发布，M2 细化）。DT 侧红线已写进 [`dts/dagu.dts:150-155`](../../../dts/dagu.dts) 的注释里。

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

SCM 调用序列照搬已验证的 GPU 路径（`package/Adreno650/kernel/zap/A650Zap.cpp:230-290`）：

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

### 3.2 输出格式：split-mode DPB（`OUTPUT`=UBWC 参考帧，`OUTPUT2`=线性 NV12）

v129 真机确认：`HFI_BUFFER_OUTPUT` 在 SM8250-AC IRIS2 上**只接受 `NV12_UBWC`**。
要拿到 DPU 能直扫的线性 NV12，必须走 **split mode**：

| 通道 | buffer 类型 | 格式 | 用途 |
|---|---|---|---|
| `HFI_BUFFER_OUTPUT` | DPB 参考帧 | **`NV12_UBWC`** | 固件内部参考帧池 |
| `HFI_BUFFER_OUTPUT2` | 显示/输出帧 | **线性 `NV12`**（`COLOR_FMT_NV12` + `HFI_BUFFER_MODE_LINEAR`） | 交给 `IOSurface` / DPU |
| 属性 | **`MULTI_STREAM`**（`VDEC_MULTI_STREAM` 族属性；精确常量名以 v130 在 `include/Iris2HfiTypes.h` 的定稿为准） | — | 启用双输出流 |

- 线性 `NV12` 是 M3/M4 的目标格式：DPU 直扫 + `IOSurface` `420v`/`420f` 描述天然匹配；
- 10-bit（M4.5）走 `P010 Linear`（`x420`）；UBWC 的 DPU 解码路径**M4.5 再评估**；
- 分辨率上限按 SKU：`kona_capabilities`（`vidc/msm_vidc_platform.c:794`）；
  8K 只对 HEVC decode 有条件支持，**不要按 8K 设计 buffer 池**；
- **硬件最小分辨率是 `96×96`**（不是 `64×64`），低于此触发 `error 0x1008`。

### 3.3 内部缓冲：Host 侧计算（不发 `BUFFER_REQUIREMENTS`）

v129 真机确认：对 SM8250 IRIS2 发 `HFI_CMD_GET_PROPERTY(HFI_PROPERTY_PARAM_BUFFER_REQUIREMENTS)`
会触发 **`SYS_ERROR 0xdeadbead`**（固件直接挂掉，只能重启链路）。
⇒ 内部缓冲由 **Host 侧计算并分配**：

| 缓冲 | 对齐 | 说明 |
|---|---|---|
| `HFI_BUFFER_INTERNAL_SCRATCH` | 4 KiB | 最坏情况下解码器单帧工作区 |
| `HFI_BUFFER_INTERNAL_SCRATCH_1` | 4 KiB | 第二块工作区（并行度相关） |
| `HFI_BUFFER_INTERNAL_PERSIST_1` | 4 KiB | 会话持久区（跨帧存活） |

计算逻辑集中在 `core/Iris2BufferCalc.{h,cpp}`（纯函数，host 可单测），
`FRAME_SIZE` 属性作用于 **`HFI_BUFFER_INPUT`**（不是 OUTPUT）。
另：**解码器不发 `CONFIG_FRAME_RATE`**（该属性仅编码器有效）。

### 3.4 NV12 → `IOSurface`：**必须递增 seed + `dc civac`**

这是整个 M4 最容易翻车的一步，铁证在用户态 Metal 桥里：

```objc
// drivers/AdrenoMetal/OfflineMetalFrontend.mm:311
if (self.surfaceSeedValid && seed == self.surfaceSeed) return;   // ← 早退！
```

`uploadSurface` 用 `IOSurfaceLock` 拿到的 **seed** 做脏判据：**seed 没变就整帧跳过上传**。
⇒ 我们的解码器把 NV12 写进 `IOSurface` 之后，**只写像素不改 seed 等于什么都没做**：
DPU 扫到的还是上一帧，表现为"视频卡住但解码器在跑"。

落地三条（顺序不可换）：

1. **写像素前** `IOSurfaceLock(surf, 0, &seed)`（写锁），把 seed 拿在手上；
2. 写完 `dc civac` 刷 cache（`IOSurface` 的 backing 是**非 cacheable 假设之外的映射**，
   固件/DMA 写进去的数据必须让 CPU 侧可见；GPU 侧的 `owner_uncached` 判据不适用于 Venus 写
   ——`A650` 那条 `NativeAdrenoPagesUncached` 只管 GPU BO）；
3. **写完必须让 seed 递增**：正常路径是 `IOSurfaceUnlock` 时内核
   （`IOSurface::setSeed`/`incrementUseCount` 语义）推进 seed；若我们绕过 `IOSurface`
   直接写物理页（DMA 直写），就必须显式 `IOSurfaceSetSeed` 递增，
   **否则 `OfflineMetalFrontend.mm:311` 永远早退**。
4. 真正的 YCbCr→RGB 转换由 [`NativeMetalYCbCr.rs`](../../../../UniXNU/drivers/AdrenoMetal/bridge/NativeMetalYCbCr.rs)
   的 compute kernel 做（`shaders/ycbcr_convert.ll` → AIR，见该文件 `YCBCR_CONVERT_AIR`），
   它**有并发上限**：`MAX_IN_FLIGHT_YCBCR = 3`（`NativeMetalYCbCr.rs:20`）。
   ⇒ 突发 4K 播放时最多 3 个全帧 backing 在飞，第 4 个会等；
   解码侧**不能假设 `IOSurface` 一写就能立刻被消费**，要按 fence 排队。

seed 来源链：`NativeBridgeMetalFrontend.mm:1813`（`surfaceSeed()`）→
`:1480`（`nmb_buffer_set_surface_seed_source`），即 KMD 侧向桥注册"往哪儿读 seed"。
我们的服务必须让这条链**读到真值**。

### 3.5 上屏：`dpu-scanout=2`

- `board.toml:183` 已是 `"dpu-scanout=2"` ⇒ DPU **直接扫合成器的 `IOSurface`**
  （display bank 的 stage 1 窗口），不做每帧 CPU 拷贝。
- 当前 `board.toml:172` 是 `"vsync=60"` + `:173` `"vsync-fixed=1"`。
  **面板原生 120 Hz**（`modules/display/notes.md` §2.5 已勘正），
  ⇒ 视频上屏链路在 60 Hz 策略下工作，M4 验收后若要 24/30 fps 内容无 3:2 抖动，
  需要回到 120 Hz 或做帧率匹配。**这是策略值，不是硬件限制**。
- 判据（沿用显示子系统）：`disp_dir == disp_ret` 1:1 增长 + `dpu_state = 0x80000004`。

---

## 4. 目录与分层

### 4.1 统一媒体目录（`package/Media/`）

```
package/Media/
├── Audio/              DaguAudio 全栈（amp/board/dsp/hal/ipc/kernel/storage/usb/tests）
└── Video/              本包
    ├── core/           硬件与调度层：Iris2Power / Iris2Pas / Iris2Smmu / Iris2BufferCalc
    │                   / Iris2Device / DaguVideoEntry（PAS 9、GDSC/时钟/复位、寄存器、
    │                   GIC INTID 206、SMMU stage-1 SID 0x2100、cache 维护、HFI 会话状态机）
    ├── hfi/            HFI 协议层：Iris2HfiPacket（包编解码）/ Iris2HfiQueue（队列环、
    │                   CMDQ0/MSGQ1/DBGQ2、50 槽、回绕）；纯逻辑、无 IOKit 依赖
    ├── codec/          AnnexBConverter.{h,cpp}（AVCC/HVCC → Annex-B）
    │                   H264/Iris2SelfTest.{h,cpp}（内置 I_PCM 自测流）
    │                   HEVC/（hvcC、HEVC 内部缓冲、10-bit——M3/M4.5）
    │                   VP9/（可选，P2）
    ├── services/       IOKit 服务层：M2 `AppleD5500` / `AppleD5500UserClient`
    │                   （8 selector 派发、IOSurface 交换、fence）+ M5 `VtParavirt`
    ├── include/        跨层契约与常量：AppleD5500Abi.h（8 selector POD + static_assert）
    │                   / Iris2Regs.h / Iris2HfiTypes.h / Iris2FirmwareBlob.h
    ├── firmware/       venus 固件 13 段（946,028 B，`.gitignore` 全忽略 + README）
    └── tests/          host 单测：selector 尺寸/偏移、Annex-B、队列环回绕、包编解码、
                        bringup 状态机、session、seed 递增（run-host-tests.sh）
```

`Camera/` **暂不创建**：camera 域（`cam_jpeg_enc` 等）当前无代码，等真正动工再开目录。

### 4.2 分层铁律（与 `package/Adreno650` 同构，别自创）

1. **`include/` 只放 POD 与常量**，零静态构造器，可被 host 测试单独编译；
2. **`hfi/` 与 `codec/` 不 include 任何 IOKit 头**——这是 host 单测能跑的前提；
3. **`core/` 不 include `services/`**，只能反向；
4. `tests/` 只依赖 `include/ hfi/ codec/` 三块 + 一个 kernel stub 目录
   （照抄 `QcomIris/tests/kernel-stub/` 的做法）；
5. 日志一律 `LOG_VERBOSE/DEBUG/INFO/WARN/ERROR/ALWAYS(TAG, SUB, …)`，先到
   `DebugTags.def` 注册；**禁止裸 `kprintf`**。

### 4.3 编码规范（`AGENTS.md` §3.1 强制）

- **类型一律取 [`package/common/types.h`](../../common/types.h)**：`UINT8/UINT16/UINT32/UINT64`、
  `INT32`、`BOOL`、`VOID`、`CHAR8`、`ADDRESS`；**不手写裸 `uint*_t`/`int*_t`/`size_t`**。
  例外只有 IOKit 虚函数覆盖与 `extern "C"` XNU 签名，且必须就近注释。
- **freestanding C++17**：零 STL、零异常、零 RTTI、**零静态构造器**
  （host 单测以静态断言把关，1,667 checks 全绿 + ASan/UBSan 全过是基线）。
- 日志分级瘦身：`INFO` 极简 / `DEBUG` 细节 / `VERBOSE` 高频。

### 4.4 构建（`scripts/dagu/`）

| 脚本 | 作用 |
|---|---|
| **`dagu-media-video.py`**（原 `dagu-video.py`） | 视频包构建：汇编 `core/ hfi/ codec/ include/`，扫描 `firmware/*.mdt+*.bNN` 生成 `DaguVideoFirmwareBlob.S`（`g_dagu_video_fw_segments[]` / `g_dagu_video_fw_segment_count`，无固件时生成空表），产出 `libDaguVideo.a` 并接入 `board.toml [kernel].archives` |
| `dagu-media-audio.py` | 音频包主构建 |
| `dagu-media-audio-hal.py` / `build-dagu-media-audio-hal.py` | 音频 HAL 用户态组件 |

产物：`libDaguVideo.a`（784,880 B，10 成员）→ `kernel.macho`（`fdb0ed1d…`，+104 KiB，0 告警）。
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
| M2 会话 | `venus sess: id=1 codec=h264 w=1920 h=1080 dpb=<n> rc=0` | 会话建立成功（`SYS_INIT_DONE` 侧 `sid=1` 已 ✅） |
| M2 能力 | `venus caps: dec=0x… enc=0x… dpb=<n> decode_order=<0/1>` | `dec_codecs` 含 H.264+HEVC 位；`decode_order` 有明确结论 |
| M3 解码 | `venus dec: in=… out=… eos=0 err=0x0` | 首帧输出，`err=0` |
| M3 中断 | `venus irq: count=<n> ack=<n> wd=0 spur=0` | `count == ack`、`wd=0`（看门狗零） |
| M4 上屏 | `venus out: seed=<n> civac=1 disp_dir=… disp_ret=…` | seed 单调递增、`disp_dir == disp_ret` |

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
| `package/Media/Audio` | 不共享代码；共享 `scripts/dagu/dagu-media-*.py` 命名与构建约定 | 真机 bringup 调试手法（USB CDC 命令、host 单测骨架） |
| `package/Adreno650` | 复用 PAS 调用封装思路与 `.incbin` 嵌入法；**不共享代码** | 提供 `A650Zap.cpp` 的 SCM 调用样板 |
| `package/Display`（`dpu-scanout=2`） | 交出 NV12 `IOSurface` + fence | 直扫该 surface，`disp_dir == disp_ret` |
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
| D7 | 统一媒体目录 `package/Media/{Audio,Video}/`，不建 `Camera/` | 语义归口清晰；camera 无代码，空目录只误导 |
| D8 | 内部缓冲 `SCRATCH`/`SCRATCH_1`/`PERSIST_1` **Host 侧计算** | 固件以 `SYS_ERROR 0xdeadbead` 拒绝 `BUFFER_REQUIREMENTS` |
| D9 | HFI 队列用 **`Device-nGnRnE`** 映射 | 固件按物理地址直写，一致性交给映射属性 |

---

## 8. 变更记录

| 日期 | 变更 |
|---|---|
| 2026-12-13 | **M0 建档**。① 21H461 链路与 `AppleD5500` 8-selector 契约落定（尺寸全量、`HEVCSupported` 门控、sel3/sel4 首 dword ≥ `0x81`、sel7 异步、sel6 无调用点），并明确 **21H461 无 paravirt/AppleAVD** ⇒ 只能同名 IOService 接管；② IRIS2 硬件规范逐条取证：4 窗口 + 5 MiB carveout（`fdt:37580/3723/7327/39596/11848`）、GDSC 顺序由 DT `-supply` 属性序决定（`msm_vidc_res_parse.c:511` + `hfi_common.c:4058`，`mvs0c@0xabf0bf8` → `mvs0@0xabf0d18`）、上电四步不可换（`hfi_common.c:4298`）、IRQ SPI 174 ⇒ INTID 206（`fdt:37581`，level-high，4-cell）、ucregion 寄存器组（`hfi_iris2.c:154-174`）与 `SHARED_QSIZE` 构成（`hfi_common.h:87-107`）、HFI 版本从固件问（`HFI_PROPERTY_SYS_IMAGE_VERSION`）、PAS 9 全序列（`fdt:7336` + `hfi_iris2.c:391-421`）、venus_ns SID `0x2100` 且 3 个 secure SID 全部跳过；③ stateful 取舍 + `HFI_PROP_DECODE_ORDER_OUTPUT` 作为可选重排手段（须先读 caps）；④ NV12 Linear → `IOSurface` 的 **seed 递增铁证**（`OfflineMetalFrontend.mm:311` 早退）+ `dc civac` + YCbCr 并发上限 3（`NativeMetalYCbCr.rs:20`）；⑤ 目录与分层铁律；⑥ 判据表（每阶段一行实证日志）。 |
| 2026-12-13 | **v129 真机实测落档**。① §2.5 记录 PAS 9 实通与固件形态（13 段/946,028 B）；② §2.4 记录 `SYS_INIT_DONE` 2 ms / `err=0` / `props=77` / 版本串 `VIDEO.VPU.1.0-00113-PROD-1`、`SESSION_INIT_DONE sid=1`；③ §2.6 记录 `apps_smmu` 私有 translating **CB=71**（SID `0x2100`）；④ §2.3 记录 INTID 206 实收、`count==ack`；⑤ §5 判据表加"真机 ✅ / v130"状态列。 |
| 2026-12-13 | **v130 协议差异与目录/规范同步**。① 新增 §2.7 **编解码能力矩阵 × 21H461**（H.264/HEVC P0、VP9 P2、VP8 P3、MPEG-2 不做、AV1 无硬件、JPEG 属 camera 域）；② §3.2 重写为 **split-mode DPB**（`OUTPUT`=`NV12_UBWC` + `OUTPUT2`=线性 `NV12` + `VDEC_MULTI_STREAM`），并记录硬件最小分辨率 **96×96**；③ 新增 §3.3 **内部缓冲 Host 侧计算**（`SCRATCH`/`SCRATCH_1`/`PERSIST_1`，`core/Iris2BufferCalc.h`），记录 `BUFFER_REQUIREMENTS` 触发 `SYS_ERROR 0xdeadbead`、`FRAME_SIZE` 属 `HFI_BUFFER_INPUT`、解码器不发 `CONFIG_FRAME_RATE`、`SYS_ERROR` 必 dump SFR；④ §4 重写为统一媒体目录 **`package/Media/{Audio,Video}`** 与 `core/ hfi/ codec/ services/ include/ firmware/ tests/` 分层，新增 §4.3 **编码规范**（`package/common/types.h` + freestanding C++17 + 零 STL/零静态构造器）与 §4.4 **构建脚本**（`dagu-media-video.py`，原 `dagu-video.py`）；⑤ 全量路径迁移 `package/Video/` → `package/Media/Video/`、`kernel/` → `core/`；⑥ §7 新增关键决策摘要表（D1–D9）。 |

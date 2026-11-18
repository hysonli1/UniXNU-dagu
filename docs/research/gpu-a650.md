# dagu（骁龙 870 / Adreno 650）GPU 移植调研

- 目标设备：小米平板 5 Pro 12.4（dagu，22081281AC，SM8250-AC / kona，**Adreno 650**，8 GB），iPadOS 17.7.11 (21H461)。
- 目标：在 XNU 上把 A650 从"零"做到 Metal 设备可用、能上屏一次 swap。
- 本文只读调研，未修改 Mac 侧仓库、未构建。所有结论给出 `文件:行` 或 URL；读不到的写「未知/待验证」，不猜 API。
- 记号：✅=本次读源码/FDT 核实；⚠️=推断或二手记录，需实测；❌=未知。

---

## 0. 结论摘要（先看这几条）

1. **GMU 冷启动已有成品**：`refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650Gmu*`（2121 行 C，含主机测试）把 Linux v6.6 `a6xx_gmu.c` 的 a650 冷启动搬到 C，覆盖 RSC/PDC、固件分块装载、boot 寄存器、HFI start、GX 上电；**不做时钟、电源、SMMU context**（文件头 `A650Gmu.h:9-10` 的"no clock, power, SMMU or GX action"只对冷启动路径成立，GX 上电实际在 `A650GmuPowerGx`，`A650Gmu.c:334-359`），也不含 GPU 核（非 GMU）的任何初始化、ZAP、SQE、CP、ring、中断。✅
2. **Adreno740 是 A7xx 后端**：Service/UserClient/VM/BO/Pool/Ring 骨架可复用，但 CP 启动（`NativeAdrenoCpInit`）、ring 提交框架（BV 线程/framed fence）、中断掩码、GMU 布局、preemption 是 A7xx 专属。✅ 已有设备实测把差异量化为**4 个文件里的 11 个分支点**（alioth 记录，见 §1.5）。⚠️/✅（记录本身是 device-verified）
3. **A650 在 alioth 上已经跑通到"桌面出现 + 已知图正确"**（同 SM8250-AC + A650），代码在 `FFT-infra/Adreno650`（Adreno740 的设备分支），这套分支点就是 dagu 的现成答案；dagu 只需要板级 glue + 固件 + 与 dagu 内存布局的差异处理。✅（记录）
4. **dagu 的两个结构性差异**（不是软件问题）：
   - dagu 的 XNU **只拥有 bank1**（`0xC0000000 + 7 GiB`，`UniXNU-dagu/dts/dagu.dts:8-13`），而 GPU 的 **PIL/ZAP 保留区在 bank0**：`pil_gpu_region@8681a000 + 0x2000`（stock FDT），cmd-db 也在 bank0（`0x80860000 + 0x20000`）。alioth/pipa 都拥有 bank0，所以没人踩过这个坑。⚠️ 这是 dagu 头号风险。
   - ZAP 是**签名固件**（`qcom,kgsl-hyp` → `qcom,firmware-name = "a650_zap"`，pas-id 13）；没有它 CP 退不出 secure 模式，等于 0 帧（alioth 的 `CP_SET_SECURE_MODE(0)` 是在 ZAP 成功后通过的）。⚠️
5. **最省事的路线**：不要从 A740 逆推寄存器，而是 **alioth 的 Adreno650 后端 + 仓库里的 A650Gmu kit + dagu 板级 glue**；第一阶段单 ring、不做 preemption/IFPC，先把 4 个里程碑（GMU→CP→已知图→Metal 设备）打通。

---

## 1. 现有资产盘点

### 1.1 `refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650Gmu*` —— 覆盖了 GMU 的哪些部分

规模：`A650Gmu.c` 396、`A650Gmu.h` 97、`A650GmuPower.c` 441、`A650GmuPower.h` 213、`A650GmuPowerTests.c` 477、`A650GmuRegions.c` 91、`A650GmuRegions.h` 38、`A650GmuRegionsTests.c` 131、`A650GmuTests.c` 237 行。

| 能力 | 位置 | 说明 |
|---|---|---|
| 窗口/芯片常量 | `A650Gmu.h:17-21` | GMU core `0x3d6a000`（0x30000）、RSCC `0x3de0000`（0x10000）、PDC `0xb290000`（0x10000）；`A650_GMU_CHIP_ID 0x06050002`（与 dagu stock FDT `qcom,chipid` 完全一致 ✅） |
| IO/时间抽象 | `A650Gmu.h:26-37` | `read32/write32/barrier` + `now_us/wait_us`，窗口号 `A650GmuCore/Rscc/Pdc`；纯回调，**没人实现**（板级要填） |
| 四个 GMU 内存区 | `A650Gmu.c:109-113` | icache iova `0x4000`（≥64 KiB）、dummy `0x60000000`、log 16 KiB、HFI 16 KiB；与 Linux a6xx 的 a650 布局一致 |
| 冷启动阶段 1–8 | `A650Gmu.c:128-272` | 见下表 |
| RSC/PDC 配置 | `A650Gmu.c:158-176` | RSCC 隐藏 TCS、PDC seq 地址、a650 RSC 睡眠/唤醒微码（`RSCC_SEQ_MEM_0_DRV0` 5 个 dword）、`pdc_in_aop` 只 start+enable；`a6xx_rpmh_stop` 超时不视为失败（`A650Gmu.c:177-184`） |
| 固件规划与装载 | `A650Gmu.c:134-138, 194-223` | 用 `AdrenoFirmwarePlanGmu` 把 `a650_gmu.bin` 分成块；ITCM/DTCM 走寄存器写，icache/dummy 走内存写；**写完全部回读比对** |
| boot 寄存器 + power_config | `A650Gmu.c:224-244` | `CM3_FW_INIT_RESULT/BOOT_CONFIG/HFI_QTBL*/AHB_FENCE_RANGE/CM3_CFG/HFI_SFR_ADDR/PWR_COL_CP_MSG/SYS_BUS_CONFIG/ICACHE/DCACHE/PWR_COL_INTER_FRAME`，chip id 编码在 `GMU_HFI_SFR_ADDR`，`RPMH_CTRL` 投票使能 |
| 复位/就绪 | `A650Gmu.c:245-268` | 从 DTCM `0xff8` 读固件版本决定 ready 值（`0xbabeface` 或 `0x100`），复位释放 → 轮询 → `HFI_CTRL_INIT` |
| HFI 启动（表） | `A650Gmu.c:290-321, 361-396` | perf 表（8 档）、带宽表、`AdrenoHfiStartupRun`；失败 poison + 回 reset |
| GX 上电 | `A650Gmu.c:323-359` | HFI id 30 `{ack=1, perf_index, ddr_vote}` + `HOST2GMU` bit30 / `GMU2HOST` bit31；判据 `SPTPRAC_PWR_CLK_STATUS(0x50d0)` 的 GX 掉电位 |
| OPP/投票表 | `A650Gmu.c:361-396` | GPU 8 档 **305/400/441.6/490/525/587/670 MHz，RPMh level 64/128/144/192/224/256/320**；带宽表 MC0/SH0/ACV + CN0；`A650GmuDdrVote` 决定是否让 GMU 代投 DDR |
| CX/时钟/命令库 | `A650GmuPower.h:26-36, 45-73, 92-99, 104-106`；API `:189-207` | 7 个窗口（GCC_GPU/GCC_VOTE/GPUCC/SMMU/GPU/GMU/RSCC）；mode 1 只读、mode 2 `gcc_gpu_cfg_ahb`、mode 3 CX GDSC + 2 个 branch、mode 6 GPLL0 投票 + `gmu_clk_src` 200 MHz + 5 个 branch；AOP command-db 解析（magic、entry 布局） |
| region 表裁剪 | `A650GmuRegions.c:20-82` | 从镜像头部 type-1 声明构造 region 表，并把 `0x10004000+0x3fe0` 越界的 4 字节裁掉（否则 `AdrenoFirmwarePlanGmu` 拒收） |
| 主机测试 | `A650GmuTests.c`、`A650GmuPowerTests.c`、`A650GmuRegionsTests.c` | 只验证寄存器序列/解析，无真机 |

**明确不含（`A650Gmu.h:9-10` 原文 + 逐文件核对）**：

- **时钟/电源/SMMU 上下文的"编排"不在其中**：`A650GmuPower*` 只提供 mode 1/2/3/6 的寄存器序列（`A650GmuPower.h:189-207`），谁在什么时机调用、失败怎么回退，是板级的责任。文件头 `A650Gmu.h:9-10` 的 "No clock, power, SMMU or GX action happens here: the caller has CX on, the GMU clocks running and the GMU's own SMMU context mapping the four memory regions." 是对冷启动函数的前置条件描述（GX 例外见 §0）。
- **SMMU 只读不写**：`A650GmuPower.h:92-99` 只给 ID0/ID1/ID2/SCR0/GFSR/SMR/S2CR 的偏移用于观测；context bank / SMR / S2CR 的编程不在 kit 里（那是 `ArmSmmu4K` + 板级的事）。
- **GPU 核（非 GMU）全缺**：没有 `a6xx_hw_init`（hwcg/protect/GBIF/UCHE GMEM）、没有 SQE 微码装载、没有 CP 启动、没有 ring/memptrs、没有中断、没有 fence。
- **没有 ZAP**：secure 模式相关一行都没有。
- **没有固件实体/pin**：`A650GmuConfig.firmware` 由调用者给（`A650Gmu.h:42`），仓库里没有 `a650_gmu.bin`。
- 没有 resume/suspend、GMU 掉电/DCVS、hang 后恢复；IFPC 未开启（`A650GmuBuildStartup` 不设 `enable_ifpc`，`A650Gmu.c:361-396`）。
- 没有板级 glue：`A650GmuIo`/`A650GpuIo` 只是函数指针结构（`A650Gmu.h:26-32`、`A650GmuPower.h:177-183`），本次未发现任何实现。

> 结论：第 1 步（固件与电源）**GMU 一半已经有代码**，缺的是"板级窗口实现 + SMMU context + 固件注入 + 上电顺序编排"。

### 1.2 `UniXNU/drivers/Adreno740` —— 哪些 A7xx 专属、哪些家族通用

仓库形态：单一 kernel kext（`Info.plist:4-22` 注册 `NativeAdrenoGpuService` / `NativeAdrenoSmmuService` / `NativeAdrenoGmuService` 三个 personality，`IOPlatformDevice` provider）；~40 个 `Native*` 源文件 + `tests/`（28 个主机测试）。

**A7xx 专属（A650 必须替换或重写）**

| 文件 | 为什么是 A7xx | 证据 |
|---|---|---|
| `NativeAdrenoA740HwInit.h` | A740 的 hwcg 54 项 + protect 46 项，脚本从 A7XX XML 生成 | 文件头注 `:5-6`；表 `:62-168` |
| `NativeAdrenoPwrup.h` / `NativeAdrenoPwrupRegs.h` | power-up 列表只打包 A7xx 形式（`cpu_gpu_lock` 的 `ifpc_len/preemption_len/dynamic_len`）；16 个 A740 专用 preemption 寄存器 | `Pwrup.h:8-15, 28-32`；`PwrupRegs.h:5-25` |
| `NativeAdrenoCpInit.*` | "One-shot **A7XX** command-processor start"：`CP_THREAD_CONTROL` + `CP_ME_INIT` + power-up 列表 | `CpInit.h:12-21` |
| `NativeAdrenoIrq.*` | 掩码是 A7XX 的十一项集合（A6xx 是 `0x03d0e242`） | `Irq.h:22, 41-42`；A6xx 值见 §1.5 |
| `NativeAdrenoRing.*` | A7XX ring：BV 线程 framing、framed fence、`a7xx_cp_smmu_info`、A7XX 的 `a6xx_set_pagetable` 入口 | `Ring.h:8, 115, 141-148, 177` |
| `NativeAdrenoPreempt.*` | 两 ring 抢占、`a7xx_cp_smmu_info` 页、GMEM save/restore、GMU keepalive | `Preempt.h:8-16, 28, 93` |
| `NativeAdrenoGmuPlatform.*` | 固定 5 个窗口（GMU core/RSCC/PDC/GPU/CX misc）+ `ShengGmu` 类型（SM8550 kit） | `GmuPlatform.h:8-16, 24-33` |
| `NativeAdrenoGmuConfig.*` | 组装 `ShengGmuConfig`：icache 0xffc000、dummy 0x4000、**debug 0x7000**、log/HFI 0x4000 | `GmuConfig.cpp:4-7` |
| `NativeAdrenoGmuMemory.*` | 固定 GMU iova：icache 0x4000、dummy 0x60000000、**debug 0x60400000**、2 GiB aperture | `GmuMemory.h:16-19` |
| `NativeAdrenoGmuContext.*` | GMU context 的 bring-up 顺序与 5 个 payload；`NativeAdrenoGmuContextPayloads` 的数组宽度是 5 | `GmuContext.h:6-13, 37, 53-58` |
| `NativeAdrenoService.cpp` | 板级 glue 直接调到 `ShengGmu*`（`#include "ShengGmuCommandDb.h"` 等） | `Service.cpp:29, 32-41`；A740 路径 `:304-537` |
| `NativeGpuPerfCounters.h` | 19 个 A7XX 计数器方案 | 文件头注释；`Adreno740/README.md:37-39` |

**家族通用（可直接复用；个别需要参数化）**

| 文件 | 作用 | 复用判断 |
|---|---|---|
| `NativeAdrenoABI.h` | kernel↔用户态固定记录 ABI（query/alloc/map/free/submit/wait/timestamp/status/queue/device-info…） | ✅ 完全通用；**`NativeAdrenoAbiDeviceInfo`（`:145-164`）就是 A650 要填的 chip_id/gmem/UBWC/VA 字段** |
| `NativeAdrenoClient.*` + `NativeAdrenoTransport` | 用户态侧的 ABI 封装（Turnip KMD 用） | ✅ 通用 |
| `NativeAdrenoUserClient.*`、`NativeAdrenoPublish.cpp` | 每进程一个 GPU 地址空间、连接/关闭、槽位与统计 | ✅ 通用（`Publish.cpp:1-14` 说明 `AGXDeviceUserClient` 类名是给沙箱用的） |
| `NativeAdrenoVm.*` / `NativeAdrenoGpuContext.*` | BO→GPU VA 映射事务；`NativeAdrenoProcessVm` 每进程页表 | ✅ 框架通用；**固定 iova 常量（`GpuContext.h:16-27`）是 A740 GMEM 决定的，A650 要改** |
| `NativeAdrenoMemory.*` / `NativeAdrenoPool.*` / `NativeAdrenoCpu.cpp` | 系统 BO、写合并 BO、DRAM 池、物理页/缓存维护 | ✅ 通用（README 专门写了池语义） |
| `NativeAdrenoSmmuMemory/SmmuContext/SmmuService` | ArmSmmu4K 之上的 context 组装、窗口服务 | ✅ 通用（bank/ASID/SID 都是入参） |
| `NativeAdrenoSubmit.*` | 提交/退休/fence/hangcheck/恢复、IB 校验、每客户端队列 | ✅ 调度骨架通用；ring 交互部分跟随 Ring ✅ 但自动继承 A7xx framing，A650 需要分支（见 §1.5） |
| `NativeAdrenoHandleIndex.h`、`NativeAdrenoStatus.h`、`NativeAdrenoSha256.*`、`NativeAdrenoKernelTime.*`、`NativeAdrenoTimer.*` | 句柄索引、fault/suspend 计数、SHA-256、时钟 | ✅ 通用 |
| `NativeGpuTrace*`、`NativeGpuLatency.h`、`NativeGpuThreadTargets.h` | 帧诊断/延迟/线程目标 | ✅ 通用（字段里 A7XX 性能计数部分不适用） |
| `NativeAdrenoFirmware.*` + `NativeAdrenoFirmwareDefaults.cpp` | 内嵌固件的长度+SHA-256 pin 校验；无固件时的 weak 空定义 | ✅ 通用（A650 三个 blob 同样走这条） |
| `NativeAdrenoAccelerator.cpp` | 注册 `IOAcceleratorES` 派生类，供 Metal 发现 | ✅ 通用 |
| `NativeAdrenoBoard.*` | 直接解析 DT `reg`/`iommus`（取 SID） | ✅ 通用（但 dagu 的设备树由 UEFI/ADT 决定，见 §3） |

**一句话判断**：Adreno740 = "A7xx 的硬件后端 + 家族通用的驱动框架"。A650 的工作量集中在"把后端换成 A6xx"，框架层几乎不动。

### 1.3 三个 kit 的边界

| kit | 提供 | 边界（不提供） | 出处 |
|---|---|---|---|
| `kits/AdrenoFirmware` | `AdrenoFirmwarePlanGmu`（镜像→块/region 规划）；`AdrenoHfi`（16 KiB 队列、序列号、ACK/错误/F2H 跳过、poison）；`AdrenoHfiStartup`（perf/bw/ACD/IFPC/core-start/start 的编码与校验，**明说 modern A6xx/A7xx wire profile**）；`AdrenoHfiVotes`（ARC 投票表解析） | 不做 SQE/ZAP、不做 CP、不做寄存器写 | `AdrenoFirmware.h:31-38`；`AdrenoHfi.h:23-32`；`AdrenoHfiStartup.h:8, 46-71` |
| `kits/AdrenoPM4` | type4/type7 包编码、A740 命令布局、constants/raster/shader/VPC | 不含 GPU hw 初始化序列、不含 A6xx 专有包 | `components.toml:361-378` |
| `kits/ArmSmmu4K` | 4 KiB 页表、context 编程、stream 路由、live 映射、审计、MMIO 适配 | 不做电源/时钟/中断/全局初始化；不覆盖 QSMMUv500 的 TBU 侧 | `components.toml:399-413`；`NativeAdrenoGmuContext.h:9-13` |

⚠️ 注：`kits/Sm8550Platform`（`components.toml:456-467`，`ShengGmu.c`/`ShengGmuCommandDb.c`）**本地未 fetch**（`UniXNU/kits/` 下只有 AdrenoFirmware/AdrenoPM4/AirNir/ArmSmmu4K/VerifiedRoot/XnuPrelink），所以 A740 侧 GMU 的具体实现本次无法逐行核对；做 A650 时不需要它。

### 1.4 AdrenoMetal（metal2vulkan + Turnip）

- 链路：`Metal → AdrenoMetal → metal2vulkan → Turnip → Darwin KMD → Adreno740 → A740`（`UniXNU/docs/porting/gpu.md:3-5`）。
- Turnip 走自己的 Darwin KMD 后端：`build-turnip-darwin.py` 用 `-Dfreedreno-kmds=darwin`（`scripts/build-turnip-darwin.py:57-58`），把内核接口换成 NativeAdreno IOKit 服务；GMEM 大小/基址由内核 `NativeAdrenoAbiDeviceInfo` 提供（`patches/mesa/turnip-darwin-kmd.patch:1855-1856`：`device->gmem_size = info->gmem_bytes; device->gmem_base = info->gmem_base;`）。
- A650 的可行性：Turnip 上游对 a6xx 支持完整（A650 是 `a6xx` gen3），AdrenoMetal 的 A740 词条（原生 half、RelaxedPrecision 等，`AdrenoMetal/README.md:3-9`）是性能策略，不是 ABI 依赖；alioth 用同一条链在 A650 上跑到了已知图正确 + 桌面出现（§1.5）。
- iOS 17 构建命令（`gpu.md:138-142`）：`build-turnip-darwin.py --target ios` → `build-adreno-metal-plugin.py --target ios` → `make-gpu-addon.py --publish build/gpuaddon.bin`；payload 侧 `--gpu-addon`，内核侧 `gpu-addon=1`。

### 1.5 任务清单之外、但对 dagu 最关键的两个资产

1. **`FFT-infra/Adreno650`（Adreno740 的设备分支，alioth 实机验证）**。alioth 设备记录把 A6xx 与 A7XX 的差异量化为 **4 个文件 11 个分支点**：`kEnableA6xx` 中断掩码 `0x03d0e242`（A7XX 是 `0x33d283c2`，"在 A6xx 核上写 A7XX 掩码会把 CP_IB1/CP_IB2 掩掉，hang 变成 fence 永不到"）；ring 取 `CP_RB_CNTL` 的 `NO_UPDATE`、6 word 的 `a6xx_submit()` 前导（`CACHE_INVALIDATE 0x31`、`PC_CCU_INVALIDATE_DEPTH 0x18`、`_COLOR 0x19`）、`CACHE_FLUSH_TS 0x04` 作 fence、无 BV 线程 framed fence；CP 启动是 `a6xx_cp_init()` 单条 8 dword `CP_ME_INIT`（`0x2f`、3 个 hardware context、`0x20000000`），无 `CP_THREAD_CONTROL`、无 power-up 列表。出处：`UniXNU/docs/.vitepress/device-records/alioth.toml:349`。⚠️（该仓库可访问性本次未验证）
2. **`unixnu-adreno6xx`（RigoLigoRLC，A642L/SM7325）**：A6xx 后端另一种实现——电源、GMU、SMMU、**ZAP 走 SCM**、寄存器 init；它的 `NativeAdrenoA6xxResources` 把窗口/中断/SMMU bank/SID 做成板级结构，是"板级资源层"的好样板。出处：`device-records/sirius-huajifruit.toml`（GPU 区 procedures/findings）。

此外，`docs/.vitepress/device-records/alioth*.toml`（3 个 alioth 设备提交）与 `sirius-huajifruit.toml` 是**比公开文档更细的实机证据**，尤其 alioth 的 GPU 区（`alioth.toml:303-380`）。

### 1.6 dagu 自身现状（零起点）

| 项 | 现状 | 出处 |
|---|---|---|
| 组件 | `include = [ArmDTPlatform, ArmCpu, SoftwareAES, XnuPrelink, DarwinBoot, ShengUfs, RamBlock, VerifiedRoot]` —— **无 GPU、无显示** | `UniXNU-dagu/board.toml:12-13` |
| 内核配置 | `# CONFIG_XNU_NATIVE_ADRENO is not set` | `UniXNU-dagu/configs/dagu_defconfig:12` |
| 内核 archives | 无 `component:Adreno740`、无 kit/accelerator 构建脚本 | `board.toml:21-50` |
| 设备树 | 只加了 memory(bank1) 与 UFS；GPU/GMU/SMMU 节点未启用 | `UniXNU-dagu/dts/dagu.dts:1-38` |
| 移植记录 | `gpu` 区 status=planned，全是占位 | `UniXNU-dagu/porting.toml:108-118` |
| SoC 层 | 明确写着"A650 GPU path is not provided by any catalog component yet" | `refs/UniXNU-sm8250-common/configs/sm8250.config:2` |

---

## 2. A650 需要新增/改动的最小文件集（(c)）

**原则**：官方 `UniXNU/` 零修改（AGENTS.md §0）；A650 相关代码全部落在 **`UniXNU-dagu/`（板级 glue/构建脚本/固件）+ SoC 仓 `refs/UniXNU-sm8250-common`（kit 已就位，如需补 GPU 非 GMU 的公共部分才动，且要上游化）+ feeds 覆盖的驱动 fork**。

### 2.1 板级 glue（新增，放 `UniXNU-dagu/package/`，参照 pipa 的 `GpuProbe.cpp`）

| 新文件（建议名） | 职责 | 对接的既有接口 |
|---|---|---|
| `package/DaguGpuWindows.cpp` | 7 个 MMIO 窗口的映射与 `read32/write32/barrier`（GCC_GPU/GCC_VOTE/GPUCC/SMMU/GPU/GMU/RSCC，基址 `A650GmuPower.h:26-36`），并把同一组回调填进 `A650GmuIo` 与 `A650GpuIo`（签名一致，`A650GmuPower.h:55-57` 说明"one board driver fills both structs"） | `A650Gmu.h:26-32`、`A650GmuPower.h:177-183` |
| `package/DaguGpuPower.cpp` | mode 1 读数 → mode 2 `gcc_gpu_cfg_ahb` → mode 3 CX GDSC + SMMU/AHB branch → mode 6 GPLL0 + `gmu_clk_src` 200 MHz + 5 branch；CX 起来后重读两个 GPUCC 前置条件（alioth 的教训：SMMU 读取必须在电源之后） | `A650GpuBringup`、`A650GmuClocksEnable`（`A650GmuPower.h:197, 200`） |
| `package/DaguGmuBoot.cpp` | AOP command-db（`0x80860000+0x20000`）→ `A650GpuCommandDbParse` → `A650GmuBuildStartup` → 申请 4 个物理连续区并映射进 GMU context → `A650GmuColdStart` → `A650GmuPowerGx` | `A650GpuCommandDbParse`（`A650GmuPower.h:193`）、`A650GmuBuildStartup/ColdStart/PowerGx`（`A650Gmu.h:87, 74, 61`）、`NativeAdrenoGmuContext/Bringup`（`GmuContext.h:42-58`） |
| `package/DaguGpuInit.cpp` | GPU 侧：`a6xx_hw_init` 等价序列（hwcg/protect/GBIF/UCHE GMEM/SECVID/CP_PROTECT）、SQE 装载、CP init、IRQ、首个 marker 提交 | 驱动 fork 里的 A6xx 后端；`AdrenoPM4`；`ArmSmmu4K` |
| `package/DaguGpuFirmware.c`（生成文件） | 三个固件的 `__DATA_CONST` 内嵌（`native_adreno_firmware_image`、`..._sqe_firmware_image`、`..._zap_image` 强定义） | `NativeAdrenoFirmwareDefaults.cpp:1-7` 的 weak 约定；`NativeAdrenoFirmware::validate` |
| `scripts/build-dagu-a650-kits.py` | 编译 `A650Gmu.c/A650GmuPower.c/A650GmuRegions.c` + `AdrenoFirmware/*.c` + `ArmSmmu4K/*.c` + `AdrenoPM4.c` + 驱动 `NativeAdreno*.cpp`，内嵌并 pin 固件，产出 `build/adreno740/libAdreno740.a`（文件名必须叫这个：sheng 的约定 + `CONFIG_XNU_NATIVE_ADRENO_ARCHIVE`） | 参照 `UniXNU-sheng/scripts/build-adreno740-kits.py`（本次读的是 Windows 侧 refs 静态快照，可能与 Mac 权威版有漂移） |
| `scripts/prepare-dagu-a650-*.py` | 生成三个头：固件 pin（bytes+sha256）、votes（chip id/使能 IFPC=0）、command-db（base/size）；对应 sheng 的 `prepare-sheng-gmu*.py` | `Service.cpp:32-41` 的 `__has_include` 机制 |

### 2.2 驱动侧（改动，走 feeds 覆盖或设备分支）

| 改动 | 说明 |
|---|---|
| 驱动源 | 用 `feeds.toml` 把 `(kind=driver, name=Adreno740)` 的 `[[source]]` 指向 A650 分支（AGENTS.md §2.5 允许"同键覆盖"；`components.toml:80-99` 的组件 ID/revision 不动）。**不要**在 dagu 里新增 catalog 组件 ID。 |
| A6xx 分支点 | 11 处（§1.5）：IRQ 掩码、`CP_RB_CNTL`、submit 前导/fence、CP init。若上游分支不可用，则按 Linux `a6xx_gpu.c` 重写这 4 个文件里的对应函数，其余不动。 |
| `NativeAdrenoGpuContext.h:16-27` | 固定 iova 必须重排：A740 的 `SQE 0x100000 / RING 0x200000 / MEMPTRS 0x300000 / PWRUP 0x301000 / SCRATCH 0x302000` 假设 **UCHE GMEM 起点 16 MiB**；A650 的 GMEM 只有 **1.125 MiB、base 0**（§3.2），kernel buffer 起点要落在 GMEM 窗口之上、client VA 起点另行确定。 |
| `NativeAdrenoGmuConfig/GmuMemory/GmuContext` | 5 payload（含 debug 0x7000）→ A650 的 4 区域（icache/dummy/log/HFI）；icache 大小以 `a650_gmu.bin` 的 region 声明为准（`A650GmuRegions.c`），不是 0xffc000。 |
| `NativeAdrenoIrq` | 掩码换 A6xx；A6xx 的 `RBBM_INT_0` 位定义不同（`CP_IB1/CP_IB2` 在 A6xx 是可用的）。 |
| `NativeAdrenoPreempt` | 第一阶段**关闭**（单 ring，`NativeAdrenoRing` 的 `preempt_/secondary_` 保持 false）；A6xx 的 preempt record 大小与 `smmu_info` 布局待核（`GpuContext.h:19-22` 说 catalog 缺省时 4192 KiB）。 |
| `NativeAdrenoSubmit` | hangcheck/恢复可留；A7xx 的两 ring/优先级映射退化为单 ring。 |

### 2.3 board.toml / defconfig / 组件（改动）

```toml
[components]
include = [..., "Adreno740", "AdrenoMetal"]        # 名称沿用 catalog（A650 代码经 feeds 覆盖进来）
```
```text
CONFIG_XNU_NATIVE_ADRENO=y
CONFIG_XNU_NATIVE_ADRENO_ARCHIVE="{tree}/build/adreno740/libAdreno740.a"
```
```toml
[kernel]
archives = [ ... , "component:Adreno740", "prepare-dagu-a650-inputs.py",
             "build-dagu-a650-kits.py", "build-adreno740-accelerator.py" ]
```
- `build-adreno740-accelerator.py` 在 `UniXNU/scripts/` 已存在（`gpu.md:68-70` 要求保留顺序：kit → accelerator）。
- `[payload] gpu_addon = true`（sheng 的写法见 `refs/UniXNU-sheng/board.toml:266-268`），并把 `--gpu-addon` 接到 payload。
- 内核参数：`gpu-bringup=1 gpu-bank=<n> gpu-asid=<n> gpu-sid=<n> gpu-slot=<n> gpu-cmddb-version=<n>`（`Service.cpp:304-311, 331-333` 的既有开关），后续再加 `fb-gpu`/`gpu-addon`/`gpu-metal`。

---

## 3. 固件与硬件输入（(d)）

### 3.1 三个固件

| 文件 | 用途（代码里怎么用） | 已知大小/证据 | 来源建议 |
|---|---|---|---|
| `a650_gmu.bin` | GMU 的 CM3 镜像；`A650GmuLoadAndStartHfi` 用 `AdrenoFirmwarePlanGmu` 切块，TCM 块走 `GMU_CM3_ITCM/DTCM_START` 寄存器，icache/dummy 块走内存（`A650Gmu.c:194-223`） | alioth 内嵌 **41548 B**（`alioth.toml:309`）；Linux catalog 的 GMU 固件名就是 `a650_gmu.bin` ⚠️（搜索摘要，未直接抓取） | 本机 vendor 固件（见 §7）；或 `linux-firmware` 的 `qcom/a650_gmu.bin`（未联网核对） |
| `a650_sqe.fw` | CP 的 SQE 微码；驱动把它拷到 GPU 地址空间并写 `CP_SQE_INSTR_BASE`（A740 的等价物 `NativeAdrenoGpuContext.h:30`：`GpuSqeBytes=0x13000`，且注释写明"**去掉第一个 dword**，如 `adreno_fw_create_bo` 所为"） | alioth 内嵌 **31632 B**（`alioth.toml:309`） | 同上；⚠️ A650 是否同样去掉首 dword 待核（A740 注释是唯一线索） |
| `a650_zap`（`.mdt`+`.b02` 或 `.mbn`） | ZAP 着色器：由 TZ/PIL 加载，成功后 GPU 才能 `CP_SET_SECURE_MODE(0)`。stock FDT：`/soc/qcom,kgsl-hyp` = `qcom,pil-tz-generic`，`qcom,pas-id = 0x0d`，`qcom,firmware-name = "a650_zap"` ✅ | alioth：vendor 的 `a650_zap.mdt` 是 `[ELF header 148][hash 6712]`，但程序头要求 hash@0x1000、b02@0x3000，**按程序头重排成 13964 B** 才被 `zapLoad`/`qcom_mdt_load` 接受（`alioth.toml:309`；同一记录 `:375` 行附近说明重排后 TrustZone 接受、`CP_SET_SECURE_MODE(0)` fenced） | **必须来自本机**（签名与设备绑定）；PIL 保留区见 §3.2 |

固件管理规则（沿用仓库既有做法）：实体不入库，放 `.cache/firmware/`，`proprietary-files.txt` 记清单；构建脚本按 `bytes + sha256` pin，不匹配就 fail（`UniXNU-sheng/scripts/build-adreno740-kits.py` 末段、`scripts/fetch-adreno-inputs.py:1-4` 同一套）。

### 3.2 dagu 的硬件事实（✅ 来自本机 stock FDT：`inputs/stock.fdt`，解析脚本 `UniXNU-dagu/scripts/parse_fdt.py`）

**GPU / GMU / 时钟 / SMMU 窗口**

| 块 | 地址/大小 | 备注 |
|---|---|---|
| kgsl-3d0 | `0x3d00000+0x40000`（`kgsl_3d0_reg_memory`）、`0x3d61000+0x800`（cx_dbgc）、`0x3de0000+0x10000`（**rscc 挂在 GPU 节点上，不在 GMU 节点**）、`0x3d8b000+0x2000`（isense_cntl）、`0x6900000+0x80000`（qdss_gfx） | 中断 **SPI 300**（`kgsl_3d0_irq`）；`qcom,chipid = 0x06050002`；`qcom,highest-bank-bit = 0x10`；`qcom,ubwc-mode = 4`；`qcom,min-access-length = 0x20`；`qcom,idle-timeout = 0x50` |
| GMU | `0x3d6a000+0x30000`、`0xb290000+0x10000`（pdc_cfg）、`0xb490000+0x10000`（pdc_seq） | 中断 304（hfi）/305（gmu）；时钟 `gmu_clk/cxo_clk/axi_clk/memnoc_clk/gpu_cc_ahb/apb_pclk`；`mboxes = aop` |
| GPUCC | `0x3d90000+0x9000`（`qcom,gpucc-kona`） | `vdd_cx`/`vdd_mx` 供电 |
| GCC GPU | `0x171000`（`gcc_gpu_cfg_ahb` 等）、vote `0x152000` | 与 `A650GmuPower.h:26-27` 一致 ✅ |
| GPU SMMU | `0x3da0000+0x10000`（`base`）+ `0x3dc2000+0x20`（`tcu-base`） | `qcom,qsmmu-v500`、`qcom,skip-init`、`qcom,use-3-lvl-tables`、`qcom,no-dynamic-asid`；全局中断 672/673，CB 中断 678–683 |
| GPU SMMU TBU | `gfx_0_tbu@3dc5000`（stream 0x000–0x3ff）、`gfx_1_tbu@3dc9000`（0x400–0x7ff） | QSMMUv500 结构，`ArmSmmu4K` 的 TBU 侧未覆盖 ⚠️ |
| RSCC | `0x3de0000+0x10000` | 与 `A650Gmu.h:17-20` 的窗口一致 ✅ |

**SMMU stream（关键，已解）**：qcom 两 cell 的 `<sid_base mask>` 语义由 FDT 数据自证——`gfx3d_user` 是 `<0 0x401>`，而 alioth 实测 GPU context 的 routes 正是 **0, 1, 0x400, 0x401** 四条（`alioth.toml:340`），即 mask 的每个置位是一个可变的地址位。

| 设备/CB | iommus | 实际 SID | 用途 |
|---|---|---|---|
| `kgsl-iommu@3da0000/gfx3d_user` | `<&kgsl_smmu 0 0x401>`，`qcom,gpu-offset = 0xa8000` | **0, 1, 0x400, 0x401** | GPU（CP）自己，4 条 |
| `.../gfx3d_secure` | `<&kgsl_smmu 2 0x400>` | 2, 0x402 | secure CB（本项目不用） |
| `qcom,gmu@3d6a000/gmu_user` | `<&kgsl_smmu 4 0x400>` | 4, 0x404 | GMU user CB（Linux 不用） |
| `qcom,gmu@3d6a000/gmu_kernel` | `<&kgsl_smmu 5 0x400>` | **5, 0x405** | GMU 的 context（alioth 的 GMU routes = 2 ⚠️ 推断正是这两条） |

**GPU 频率/电压（OPP）**：`/soc/gpu-opp-table_v2` 七档，`opp-microvolt` 就是 RPMh level：

| MHz | 305 | 400 | 441.6 | 490 | 525 | 587 | 670 |
|---|---|---|---|---|---|---|---|
| RPMh level | 64 | 128 | 144 | 192 | 224 | 256 | 320 |

**与 `A650GmuBuildStartup` 的硬编码表逐项相同**（`A650Gmu.c:366-369`：`gpu_hz[8]={0,305,400,441.6,490,525,587,670}`、`gpu_level[8]={0,64,128,144,192,224,256,320}`）✅——pipa 与本机同 SoC，这张表可以直接用（但仍应改为板级输入）。

**速度档（决定最高频）**：stock DTS 有 5 个 speed-bin（0–4）；`qcom,gpu-pwrlevels-0` 顶档 **587 MHz**（`initial-pwrlevel=5`），bin1–4 顶档 670 MHz；efuse 在 `qfprom@780000/gpu_speed_bin@419b` bits 5:3，`gpu_lm_efuse@45c8` 是 isense 斜率。⚠️ **不要无条件用 perf 7（670）**，bin0 器件上属于超规格。

**内存与保留区（dagu 特有风险）**：

| 区域 | 地址 | dagu 是否拥有 |
|---|---|---|
| DRAM bank0 | `0x80000000+0x3bb00000` | ❌ **不拥有**（`dts/dagu.dts:8-13` 只映射 bank1） |
| DRAM bank1 | `0xc0000000+0x1c0000000` | ✅ owned window（`owned_memory_size = 0x100000000`，`board.toml:180-182`） |
| cmd-db | `0x80860000+0x20000` | ❌ 在 bank0（`docs/STOCK-FDT-ANALYSIS.md:20`；`A650GmuPower.h:34-35` 同址） |
| PIL GPU（ZAP） | `0x8681a000+0x2000`，`no-map` | ❌ 在 bank0（stock FDT `/reserved-memory/pil_gpu_region@8681a000`） |
| splash / 帧缓冲 | `0x9c000000+0x2300000` | ❌ 在 bank0（显示要用，届时同样要处理） |

> 这三块 bank0 区域怎么访问，取决于 XNU 侧能否为"非 owned 的物理页"建立映射（UFS 的 MMIO 走 `IODeviceMemory` 没问题，但那是设备地址不是 DRAM）。**未知/待验证**，需要用一次最小探针实验回答（见 §7 的 dump 需求）。若必须让 ZAP 落在 `0x8681a000`，则要么补 bank0 的 owned/excluded-range 支持（AGENTS 提到 `dagu.dts` 注释里"bank0 等 excluded-ranges patch 移植"），要么走"BO + SCM 传 PA"的替代路径（A6xx 的 zap 加载方式允许镜像在任意物理页，需核 fork 实现）。

### 3.3 GMEM / UBWC / GPU VA

- GMEM：Linux catalog 的 A650 是 `gmem = SZ_1M + SZ_128K = 0x120000`（1.125 MiB）⚠️（搜索摘要，未直接抓取）；`MSM_PARAM_GMEM_BASE` 对 a650 family 返回 **0**（同上，⚠️）。
- 因此 GPU VA 的 **0–0x120000 是 UCHE GMEM 窗口**。A740 的 kernel buffer（SQE `0x100000`、ring `0x200000`…）全部压在它的 UCHE GMEM 窗口（16 MiB 起，`NativeAdrenoGpuContext.h:8`）**之下**；A650 的 GMEM 从 0 开始，所以 **kernel BO 必须整体上移到 0x120000 之上**，client VA 起点另行确定（A740 是 `0x1_00000000`，`GpuContext.h:27`）。⚠️ A650 的具体起点本次未见，需按 Linux msm 的 VA 分配规则或 `Adreno650` fork 复核。
- UBWC：`ubwc-mode = 4`（UBWC 4.0）+ `highest-bank-bit = 16`，要填进 `NativeAdrenoAbiDeviceInfo.ubwc_version / highest_bank_bit / ubwc_swizzle / macrotile_mode`（`NativeAdrenoABI.h:151-164`）；Turnip 用 `info->gmem_base/gmem_size`（§1.4）。
- `uche_trap_base`：A740 用 `A740_UCHE_TRAP_BASE 0x00e09`（`NativeAdrenoA740HwInit.h:15`）和 `UCHE_GMEM_RANGE_MIN/MAX`（`:17-18`）；A6xx 的 UCHE 寄存器偏移需按 a6xx.xml 重取 ⚠️。

---

## 4. 实施路线与每阶段判据（(e)）

总原则：**每阶段只加一条最小链路，判据是"日志行/寄存器读数/图像"，失败要能定位到阶段**（A650 kit 的 `A650GmuResult.phase` 就是为此设计的，`A650Gmu.h:51-58`）。

| 阶段 | 目标 | 最小改动集 | 通过判据（日志/读数） | 失败怎么读 |
|---|---|---|---|---|
| **P0 只读盘点** | 证明窗口可读、SMMU/GMU 上电状态、速度档 | `DaguGpuWindows.cpp` + 一个 `gpu-bringup=0` 的只读探针 | 读到：`RBBM_STATUS`、`ID0/ID1/ID2`（SMMU）、`SCR0/GFSR`、SMR/S2CR 现状、`CM3_SYSRESET`、speed_bin；且与 §3.2 表一致 | 读挂死→电源未开（alioth 的"deaf core"教训：不要在未上电时读 GMU 宽窗口） |
| **P1 CX + 时钟** | mode 2→3→6 | `DaguGpuPower.cpp` | `gpu_cc` CX GDSCR `PWR_ON`、`gds_hw_ctrl` 正常、`gmu_clk_src`=200 MHz、5 个 branch CLK_OFF=0；参照 alioth `GPU m6 gcc=ok cc=ok smmu=ok cx1 clocks1` | GDSC 超时=GPLL0 投票/父时钟没设；branch 仍 off=父源没起 |
| **P2 GMU 启动 + HFI** | GMU context（2 routes）+ 4 区 + cold start + HFI ACK | `DaguGmuBoot.cpp` + `NativeAdrenoGmuContext`（4 区变体）+ 固件注入 | `A650GmuResult`：`phase=8`、`reset_verified=1`、`firmware_ready_observed=1`、`hfi_ready_observed=1`、`firmware_version` 合理；`A650GmuStartupResult.protocol.stage=Complete`；对照 alioth：`GMU firmware in 16 blocks, version 20010008, cm3 1, HFI acked c6`（`alioth.toml:191/194` 同类行） | `phase=2` 卡 reset/RSC → GMU 时钟/CX；`phase=4` 回读不符 → 映射/缓存属性（必须是 Normal non-cacheable）；`phase=6` 等不到 ready → 固件版本/ITCM 装载 |
| **P3 GPU context + CP + 第一个 marker** | 4 条 stream 的 GPU context、SQE、`a6xx_hw_init`、CP init、`CP_MEM_WRITE` marker | `DaguGpuInit.cpp` + 驱动的 A6xx 分支（IRQ/CP/ring） | `routes 4`（bank/ASID/<sid>）、`CP ok init 0`、marker（如 `0xa6500c0d`）由 CP 写、CPU 读回一致、`rptr==wptr`、`CP_HW_FAULT=0`；对照 alioth `GPUROW18/19/20`（`alioth.toml:340`） | marker 不回读=IB 地址/SMMU 翻译错；rptr 不动=CP 没起来（`CP_ME_INIT` 头/`CP_RB_CNTL` 错，见 §1.5 的 A6xx 值） |
| **P4 一次 IB + fence** | 48 B IB，尾部 `CACHE_FLUSH_TS` 写 fence 页 | ring/memptrs + `NativeAdrenoSubmit`（单 ring） | fence 值前进、无 timeout、`[gpu jobs]` 有记录；A740 的做法可参考（`Ring.h:141-148`），A6xx 的 6 word 前导见 §1.5 | fence 不动=中断掩码错（A7XX 掩码会掩掉 CP_IB1/2）；`CP_HW_FAULT` 非 0=包格式 |
| **P5 已知图 → Metal 设备** | Turnip/插件构建 + 一次 clear pass 出四色；Metal 设备被发现 | `build-turnip-darwin.py --target ios`、`build-adreno-metal-plugin.py --target ios`、`make-gpu-addon.py --publish`；`DeviceInfo` 填 UBWC/GMEM | 内核侧 `METAL ok`、`GPUCLI askers` 有真实进程；用户态冒烟图颜色正确（alioth：`GTPROB2` 四色 `A3366cc/B0a141e/C1e1e1e/Dcccccc`，`alioth.toml` 末条 evidence） | 设备不出现=accelerator/沙箱/类名；出图错=UBWC/GMEM/Turnip 参数 |
| **P6 上屏 swap** | 先 CPU 拷贝，再 `fb-gpu=1` | GopFramebuffer 组件 + 显示驱动 + 插件 `GpuScanoutClient` | `GPUFB`/`PANEL` 非黑、`GPUSWAP` accepted 计数增长、`GPUFRAME offered/done` | 见 §5 |

> 时间预算建议：P0–P2 是"读懂 + 接线"，P3–P4 是唯一需要真正写硬件代码的地方（如果 `Adreno650` fork 可用，P3–P4 基本是接线；否则是 4 个文件的重写），P5 主要是构建/打包摩擦，P6 取决于显示驱动是否存在。

---

## 5. 与显示的关系（GopFramebuffer 的三条呈现路径）

**dagu 现状**：`[components] include` 里没有 `GopFramebuffer`（`board.toml:13`），所以目前只有固件帧缓冲（`dagu-video-physical.patch` 把 DarwinBoot 交下来的视频内存做映射，`patches/xnu/series:30-32`）。也就是说：**显示驱动本身也还没接**，GPU 上屏依赖它。

| 路径 | 机制 | 依赖 | 出处 |
|---|---|---|---|
| **(1) CPU 拷贝**（默认） | 显示驱动把 surface 用 CPU memcpy 进扫描内存，vsync 定时器驱动刷新 | 只要 `GopFramebuffer` + 可写的扫描内存（固件帧缓冲/splash 区）+ `vsync=<Hz>`；**不依赖 GPU** | `drivers/GopFramebuffer/README.md:3-6`；`NativeGOPPresenter.cpp:107` |
| **(2) GPU 拷贝** `fb-gpu=1` | 显示驱动把整帧 offer 给特权 GPU 客户端，由 GPU blit（半浮点走 compute 转换）写进扫描内存；SWAP 在 GPU 退休后完成 | Metal 设备 + AdrenoMetal 插件 + 把扫描内存映射进 frame server；`fb-gpu=1` 时 **CPU 拷贝被彻底关掉**（`kIOReturnUnsupported`），失败只能回退 | `NativeLegacyDisplay.cpp:49-52, 697`；`NativeGOPresenter.cpp:107, 122`；`GpuScanoutClient.h:2-8`；`GpuScanoutPresenter.h:2-12` |
| **(3) direct scanout** `dpu-scanout=2` | 显示管道自己取 8-bit surface（不经过 GPU/CPU 拷贝） | 真正的 DPU/DSI 驱动 + SDE SMMU（FDT 里 `smmu_sde_unsec` sid `0x820` mask `0x402`）+ IOSurface 导入 | `GopFramebuffer/README.md:6-8`；alioth 实测 `dpu-scanout=2` 仍是 `ds=0`（源 gate 在 `native_ufs_dpu_state` bit31，`alioth.toml:272`） |

**先做哪条**：**(1) → (2)**。(1) 与 GPU 完全解耦，能先把 SpringBoard/UI 弄到屏上并作为 GPU 的"对照基线"；(2) 是在 (1) 之上加一条 GPU 快路径；(3) 需要一整套 DPU 驱动，不属于本轮（alioth 都没有跑通）。

**为什么值得先做 (1)**：GPU 起来之前 SpringBoard/mediaserverd 的 SIGTRAP 未必是 GPU 引起。已知的通用机制是"没有 Metal 设备时 CoreUI/CoreImage 回退到 OpenGL 并在 `CI::GLContext::init()` 崩"（`device-records/sirius-huajifruit.toml` 的 GPU findings）。dagu 需要用自己的 trap 探针确认 pc（`patches/xnu/series:56-59` 里 stashed 的 `dagu-trap-report.patch` 就是干这个的），否则会把显示问题误判成 GPU 问题。

---

## 6. 工作量与风险

### 6.1 量级（相对）

| 工作 | 量级 | 主要不确定性 |
|---|---|---|
| P0–P2（窗口/电源/时钟/GMU/HFI） | **S–M**（数人日；主要是接线与板级参数） | bank0 映射（cmd-db 读取）；GMU 区域物理连续性 |
| P3–P4（GPU context/SQE/CP/ring/fence） | **M–L**（若 `Adreno650` fork 可用：接线 3–5 日；若必须重写：1–2 周） | A6xx 分支点是否完整、`a650_sqe.fw` 首 dword、CP_ME_INIT 头 |
| P5（已知图 + Metal 设备） | **M**（构建/打包摩擦为主） | Turnip Darwin KMD 与 A6xx 的配合（alioth 已证可行） |
| P6（上屏） | **M**（取决于显示驱动） | 面板/DPU 完全没做 |

### 6.2 风险清单（按"会不会卡死"排序）

| # | 风险 | 后果 | 依据/缓解 |
|---|---|---|---|
| 1 | **ZAP 拿不到 / 重排后 TZ 拒绝** | GPU 停在 secure 模式，**任何渲染都是 0 帧**，且没有软件兜底 | alioth 必须重排（`alioth.toml:309`）并靠 TZ 接受后 `CP_SET_SECURE_MODE(0)` 才通（同记录 `:375` 附近） |
| 2 | **bank0 不可映射**：ZAP 区 `0x8681a000`、cmd-db `0x80860000`、splash `0x9c000000` 都在 bank0 | P2 读 cmd-db 失败；ZAP 无法落位；P6 无扫描内存 | dagu `dts:8-13` 只拥有 bank1；需要一次最小探针（§7）或补 excluded-ranges/bank0 支持 |
| 3 | 频率档位选错（bin0 用 670 MHz） | 不稳定性/花屏/复位，难定位 | stock FDT 的 5 个 speed-bin：bin0 顶 587 MHz（§3.2） |
| 4 | SMMU idle slot 不是 `0x00020000`（本机可能是 `0x000203ff`） | attach 返回 `e00002ca`，所有 stream 无路由 | alioth 的结论：attach 前把要用的 slot 写成 `0x00020000`；**写 0 更糟**（FAULT→TRANSLATE） |
| 5 | BO 池要物理连续 | 请求 1536 MiB 失败后降级，SpringBoard 可能 `OutOfMemory(Device)` | alioth 实测只能拿到 768 MiB（`alioth.toml` 的 pool 条目）；dagu 只有 4 GiB owned window，池要更保守 |
| 6 | 无串口 | 所有判据只能靠 BootLog 持久化 + 二维码 | dagu 已有 bootlog 机制（`package/BootLog.cpp`） |
| 7 | A6xx 的寄存器表（hwcg/protect/UCHE）需要重新生成 | 用错表→时钟门控/保护命中，表现为随机 hang | A740 的表是脚本从 XML 生成的（`NativeAdrenoA740HwInit.h:5-6`），A650 应同法生成 |
| 8 | preemption 复杂度 | 第一阶段关掉即可（单 ring） | `Preempt.h` 是 A7xx 两 ring 方案；A6xx 可后置 |

---

## 7. 需要用户提供的信息清单

### 7.1 文件级（精确文件名/来源）

1. **三个 GPU 固件**（最高优先）：
   - 首选：平板还留着 Android，直接从 vendor 分区取（PIL 固件通常不在 `/vendor/firmware` 而在 `/vendor/firmware_mnt/image`，且文件名带 `.mdt/.b02/.mbn`）：
     ```sh
     adb shell su -c 'ls -l /vendor/firmware_mnt/image | grep -i a650'
     adb shell su -c 'cat /proc/partitions'          # 确认 vendor 分区仍在
     adb pull /vendor/firmware_mnt/image/a650_zap.mdt  <本地目录>
     adb pull /vendor/firmware_mnt/image/a650_zap.b02  <本地目录>
     adb pull /vendor/firmware_mnt/image/a650_gmu.bin  <本地目录>
     adb pull /vendor/firmware_mnt/image/a650_sqe.fw   <本地目录>
     ```
     每个文件都要 `sha256sum` 与 `ls -l` 大小。
   - 备选：从 stock 的 `vendor.img`/`super` 里解（哪位有原始包就提供），或 `linux-firmware` 的 `qcom/a650_gmu.bin`、`qcom/a650_sqe.fw`（**ZAP 必须本机**，因为签名/机型绑定）。
   - 若 Android 已被清空：需要一份本机型的完整官方包（含 vendor）或别人同机型的 dump。
2. **ZAP 的两种形态都发**（`.mdt` + `.b02`，或厂商合并过的 `.mbn`），以便按程序头重排（§3.1）。
3. dagu 的 stock `vbmeta`/`vendor_boot` 不必要；但**如果平板上有 `/vendor/etc/…gpu…` 的配置文件**（如 `kgsl` 的 `gpu_freq_table`、`adreno_config`），一并提供。

### 7.2 dump 级

| 要什么 | 命令 | 用来确认 |
|---|---|---|
| GPU 相关 dmesg | `adb shell su -c 'dmesg' \| grep -iE 'kgsl|adreno|gmu|zap|smmu\|iommu\|gpu'` | ZAP 是否加载成功、GMU 固件版本、SMMU stream/CB 实际用法 |
| kgsl sysfs | `adb shell su -c 'ls /sys/class/kgsl/kgsl-3d0; cat /sys/class/kgsl/kgsl-3d0/gpu_model /sys/class/kgsl/kgsl-3d0/gpu_speed_bin /sys/class/kgsl/kgsl-3d0/devfreq/available_frequencies /sys/class/kgsl/kgsl-3d0/devfreq/cur_freq /sys/class/kgsl/kgsl-3d0/power_levels'` | 速度档（决定最高频）、厂商实际频率表、与 FDT 是否一致 |
| firmware 目录清单 | `adb shell su -c 'ls -l /vendor/firmware_mnt/image \| head -100'`、`ls -l /vendor/firmware` | 固件命名与来源 |
| iomem | `adb shell su -c 'cat /proc/iomem'` | 0x3d00000/0x3d6a000/0x3da0000/0x8681a000/0x80860000 是否被保留/被谁占用 |
| GPU 频率/电压表（厂商） | 上面 `power_levels` + `dmesg` 的 "kgsl" 时钟行 | 校验 §3.2 的 7 档 |
| 面板/显示（P6 才需要） | `dmesg \| grep -iE 'dsi|panel|backlight'`；`ls /sys/class/backlight` | 显示驱动选型 |
| 当前 UniXNU 的 P0 读数 | 按 §4 P0 的探针输出 | 决定 bank0 是否可映射 |

### 7.3 可参考的社区资料（本次用到/建议读）

- `https://unixnu.com/porting/gpu`（官方 GPU 流程，本次已抓取）；对应中文 `/zh/porting/gpu`。
- `UniXNU/docs/porting/gpu.md`、`gpu-diagnostics.md`（本仓库，逐行引用过）。
- `UniXNU/docs/.vitepress/device-records/alioth*.toml`、`sirius-huajifruit.toml`（**最详实的 A650/A6xx 实机证据**）。
- `UniXNU-pipa`（A650 kit 的来源，`xVanTuring/UniXNU-pipa`，本次未抓取）、`UniXNU-sheng`（A740 参考板）、`FFT-infra/Adreno650`（A650 驱动，alioth 用）、`RigoLigoRLC/unixnu-adreno6xx`（A642L 的 A6xx 后端，含 ZAP via SCM）。
- Linux：`drivers/gpu/drm/msm/adreno/{a6xx_catalog.c,a6xx_gpu.c,a6xx_gmu.c,a6xx_preempt.c,a6xx_hfi.c}`、`registers/adreno/{a6xx.xml.h,a6xx_gmu.xml.h}`（本次因网络限制**未能抓原文**，文中的 Linux 侧数值均来自仓库内已有引用或搜索摘要 ⚠️）。
- Mesa：Turnip 的 a6xx 后端 + 本仓库 `patches/mesa/turnip-darwin-kmd.patch`。

---

## 8. 本次调研的核对状态（诚实边界）

| 已逐行读 | 未读/未取到 |
|---|---|
| `refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650Gmu.{c,h}`、`A650GmuPower.h`、`A650GmuRegions.{c,h}`、`README.md`、`configs/sm8250.config`、`dts/sm8250.dtsi`（GPU/GMU/SMMU 节） | `A650GmuPower.c`（仅读头文件与 README 摘要）、`A650Gmu*Tests.c`（只知有 PASS 行）、`Sm8550Platform` kit（未 fetch） |
| `UniXNU/drivers/Adreno740` 的 README、ABI、GmuPlatform/Config/Memory/Context、GpuContext、Ring/Preempt/CpInit/Pwrup/Irq/Submit 头、Service.cpp 关键段、Publish/Client/Vm 头 | `NativeAdrenoMemory/Pool/Cpu/Submit` 的完整实现（按文件头判断为通用层）、`tests/` |
| `UniXNU/drivers/AdrenoMetal` README、GpuScanoutPresenter/Client 头、`GopFramebuffer` README + NativeGOPPresenter/NativeLegacyDisplay 关键行 | `NativeBridgeMetalFrontend.mm`（391 KB）内部实现 |
| `UniXNU/docs/porting/gpu.md`、`gpu-diagnostics.md`；`UniXNU/components.toml` 的 Adreno* 条目；`scripts/build-turnip-darwin.py`、`make-gpu-addon.py`、`fetch-adreno-inputs.py`、`scripts/data/adreno-inputs.json`、`build-adreno740-accelerator.py` 头 | `build-arm-driver.py` 的 Adreno740 recipe 细节、metal2vulkan 输入 pin |
| `UniXNU-dagu` 的 `board.toml`、`defconfig`、`dts/dagu.dts`、`patches/xnu/series`、`porting.toml`、`docs/STOCK-FDT-ANALYSIS.md` | 其它 dagu 文档 |
| 本机 stock FDT 实测（GPU/GMU/SMMU/TBU/OPP/speed-bin/PIL/cmd-db） | Linux 原文（网络抓不到 raw.githubusercontent / git.kernel.org 返回 404）、`Adreno650` 源码（不在本工作区） |

> 若后续拿到 `Adreno650` 源码或 Linux 原文，需要回填的三处：①A650 的 kernel BO 起始 VA；②`a650_sqe.fw` 是否去首 dword；③preemption record 大小与 `smmu_info` 布局。

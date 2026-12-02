# package/Gpu — GPU 架构（living）
>
> **计划与进度看 [`PLAN.md`](PLAN.md)**（本文件只讲架构：分层、模块、调用链、判据）。

> **本文是架构与现状的单一事实来源**。它描述"现在是什么、到哪一步、卡在哪"，而不是
> "当初打算怎么做"。设计意图保留在阶段表与偏离清单里，两者放在一起对照。
>
> **维护约定**：改动属于架构级（入口、协议、模块边界、投递链、阻塞结论）时，**直接改对应
> 章节**并更新 §12 变更记录；不要往文末追加"补充说明"——那是本文档反复失真的原因。
>
> 最后更新：2026-12-05 04:48（**里程碑 A5 通过（fl44）**：`backboardd` 首个真实 4420 B Metal/Vulkan IB 在 Adreno 650 上 **207 µs** 执行完成，`WaitFence` 1 次 poll 回信号，`GetStatus faults=0 suspends=0`，全部客户端 BO 走 `leaf=0xf47` WB-IS 硬件 IO 一致；当前进军 A6 `SpringBoard` UI 首帧）。
> 权威参考：开源 kernel `drivers/gpu/msm/`（上电/写寄存器顺序以此为准，任何偏差要能指出行号）；
> 设备树取自 `dagu_images/…/vendor_boot.img` 内 DTB（不是 dtbo.img，dtbo 内无 GPU 节点）。

---

## 0. 现在在哪里（一页读懂）

**一句话**：内核侧全链路已通（`fl37`/`fl38` 零内核报错），`fl40`（`0100563f`，待刷）在保留 `artwork-display-gamut=sRGB` 基础上一次打包落地 **M3.7 前端补丁**（`XR10 550..555 → RGBA16Float` + iOS 17 `pipelineLibrary:` SPI + `renderStderr=false`，零改 `UniXNU/`）及 **M4 前置全部 P0/P1 内核修复**（A650 `HwInit` UBWC/UCHE/CP_PROTECT、GAP-10 SMMU WB-IS + `ACTLR.CPRE`、F2/F3/C2 并发锁与 owner 校验、`memptrs.fence` 单调性与 `CP_RB_WPTR` GMU 重试），目标是在本轮真机直接跨过 `Pb3a8/luma_boost_lph` 崩溃并进入首次真实 `Submit`。
floor 已绕过（§9.5），架构审计已完成，**骨架重构 5 项全部完成并逐项真机验证**（§11.4），下一步进 fill 阶段。

| 环节 | 状态 | 证据/位置 |
|---|---|---|
| 窗口映射 / 电源 / SMMU / GMU 冷启动 / GX / CP / fence | ✅ 真机通过 | §3.2 |
| IOKit 发布 + user client + 隧道 + mailbox | ✅ 真机通过 | §5.2、§5.3 |
| ABI v2（20 方法）与官方插件对接 | ✅ 真机通过 | §5.1 |
| `AGXAccelerator`（真 `IOAcceleratorES` 子类）被 Metal 发现 | ✅ `matching IOAcceleratorES -> 1` | §5.6 |
| addon 投递 + 两处挂载 + 信任包 | ✅ `stage=5 status=0 files=10` | §8 |
| 插件加载 → 连接 → `Query/GetDeviceInfo/SetPriority/GetTimestamp×2` | ✅ 全部成功、时钟递增 | §9.1 |
| **`vkCreateDevice`** | ✅ **已发生**（floor 补丁后） | §9.5 |
| 设备创建阶段的 `BoAlloc / BoMap / BoCpuMap` | ✅ 多进程通过（含 6 MiB 大 BO） | §9.5 |
| **`Submit` / `WaitFence`** | ✅ **fl44 真机通过（A5）**：`0x70a36000` (4420 B/1105 dwords) **207 µs** 消费、`fence 2` 1 poll 回信号、`faults=0` | §9.6 |
| 当前阻塞 | **A5 已通过，进入 A6（UI 首帧）**：`fl44` Run 2 实机零崩溃、零 fault、零超时，284 s 时 `containermanagerd` 仍在 `smp=0` 单核扫描容器（`ustate`），`SpringBoard` 尚未接管屏幕；待多等几分钟验首帧渲染，并可顺手移除客户端 BO 上无用的内核 `kIOMapInhibitCache` 别名 | §8、§9.6、`PLAN.md` §3 |
| GPU↔UFS 解耦 | ✅ **四层全部断开**（符号/链接/执行时机/**触发源**） | §11.1 |
| **架构审计** | ✅ 10 模块 + 主报告：43 条差距（P0×3/P1×17/P2×19/P3×4） | `_work/reports/gpu-audit-master.md` |
| **SK-01 拆分 cp** | ✅ 真机验证（cp/ring/submit 三 TU，24 符号守恒） | §11.4 |
| **SK-02 拆分 service** | ✅ 真机验证（Publish/UserClient/Diag 三 TU，符号守恒） | §11.4 |
| 待落地补丁草案 | 7 份已评审：`BoMap 越界`、`WaitFence 超时`、`IRQ ack/hang`、`hwcg`、`DeviceInfo`、`GAP-06 否决` | `_work/patches-proposed/` |

**不要再去查的地方**（已被证据排除）：`chip_id` 编码、`fd_dev_gen`、cache UUID、WSI、
`Query.flags` 的 `OwnedCoherent`、内核栈、`gDevice` 生命周期、页表 L3 槽位（已由 96 解决）。

**已被推翻的审计结论（不要再修）**：`AHB_FENCE_RANGE_0` 的 `0x802800A0` **不是错的**——mainline 与真机
读回都是它，该寄存器无位域表（magic register），`0x80A008A0` 只是 vendor 分支口径（§12）。

---

## 1. 分层与真实调用链

### 1.1 内核侧（当前真实路径）

```
boot arg: gpu-addon=1 … dagu-gpu-start=1        (board.toml:188,218；关键项必须靠前)
        │
        ▼
内核初始化（设备层补丁 patches/xnu/dagu-gpu-bringup-register.patch）
        │  bsd_init.c 在 vfsinit() 之后 weak 调用 dagu_platform_late_init()
        │  —— 存储驱动里**没有任何** GPU 引用（§11.1 P1+）
        ▼
package/Gpu/kernel/DaguGpuBringUpService.cpp   dagu_platform_late_init()
        │  只登记：gIOCatalogue->addDrivers({IOClass=DaguGpuBringUpService,
        │                                     IOProviderClass=IOResources})
        ▼
        ⋮  IOKit 匹配（真机约 40 s）
        ▼
DaguGpuBringUpService::start(provider=IOResources)
        │  → dagu_gpu_bring_up()（执行时机已从 UFS 线程移到 IOKit，§11.1 P1）
        ▼
package/Gpu/kernel/DaguGpuStubs.cpp  dagu_gpu_probe_run()  ── boot arg 分发 ──┐
        │  （原在 package/，P1 时搬进 package/Gpu/kernel/）                     │
        ▼                                                                       │
package/Gpu/kernel/DaguGpuEntry.cpp  dagu_gpu_start_run()                       │
        │  （gDevice/GpuBoard/GpuTrace 堆分配，故意泄漏，与内核同生命周期）
        ▼
core/GpuDevice ──┬── GpuIo      → A650KernelIo            （board/a650/）
        │        ├── GpuPower   → A650Power               （power/）
        │        ├── GpuSmmu    → A650Smmu                （smmu/）
        │        │                   └── A650Vm           （vm/，SK-03 接缝：内部仍是 PageTable，纯转发）
        │        ├── GpuMemory  → A650Memory              （memory/）
        │        ├── Gmu        → A650GmuAdapter          （gmu/）
        │        ├── GpuCp      → A650Cp + A650Ring + A650Submit   （cp/·ring/·submit/，SK-01 拆分）
        │        └── GpuIrq     → A650Irq                 （irq/，仍为轮询；GIC 接线待 FL-05）
        ▼
service/  （SK-02 拆分：原 1196 行 A650Accelerator.cpp 已删除）
    ├─ A650Publish.cpp        发布 IOService "NativeAdrenoGpu"（兜底）
    │                         + AGXAccelerator : IOAcceleratorES（Metal 发现目标，§5.6）
    │                         + MakeUserClient / PublishAccelerator / SelfTestSubmitPath
    ├─ A650UserClient.cpp     AGXDeviceUserClient（20 方法，官方 ABI v2）
    │                         隧道 + mailbox + SetMetadata 文本回传（§5.2–§5.4）
    ├─ A650ServiceState.h     跨 TU 共享状态（gInfo/gArena/gDevice/gFenceSeq/单客户端门）
    ├─ A650BoArena            BO 分配/映射/句柄
    ├─ A650Abi.h              线协议布局（28 条 static_assert 钉死）
    └─ diag/A650Diag.cpp      方法名/返回码/方法集/按 pid 连接取证表
```

### 1.2 用户态三段（不是我们的代码，但决定成败）

| 段 | 角色 | 关键事实 |
|---|---|---|
| 插件 `NativeAdrenoMetal.bundle` | Metal 发现的 `_MTLDevice` 子类 | 由 Metal 按 `MetalPluginName` 加载；**每个进程各跑一份** |
| 桥接 `NativeMetalBridge.rs` + `metal2vulkan-runtime` | 把 Metal 调用翻译成 Vulkan | **runtime floor** 决定"这台 Vulkan 设备能不能用"（§9.3） |
| 后端 `libvulkan_freedreno.dylib`（Turnip） | 真正的 Vulkan 驱动 | 通过本驱动暴露的 user client 与 GPU 对话 |

调用方向：`Metal → 插件 → bridge → Turnip → (隧道) → 本驱动`。

### 1.3 投递与信任（不改内核也能换用户态）

`addon 打包 → payload 载荷 → DarwinBoot 写 memory-map → 内核安装/挂载`，详见 §8。
**这条链已真机验证可用**，是迭代用户态的唯一通道。

---

## 2. 模块清单与实现状态

| 模块 | 抽象 | 实现 | 状态 | 完成判据（可观测） |
|---|---|---|---|---|
| I/O 窗口 | `GpuIo` | `A650KernelIo` | ✅ | 读回 chipid / `GPU_CC_CX_GDSCR` |
| 电源 | `GpuPower` | `A650Power` | ✅ | `CX_GDSCR.bit31=1`、`SPTPRAC_PWR_CLK_STATUS` bit6/7 清 |
| SMMU | `GpuSmmu` | `A650Smmu` → `A650Vm` → `A650SmmuPageTable` | ✅ | SMR/S2CR/CB0 读回一致、`CBn_FSR` 为 0、`Unmap` 后 TLBIALL |
| VM（接缝） | `A650Vm` | `vm/A650Vm.h`（纯转发，无新逻辑） | ⚙️ 壳 | SK-03：为"每客户端 VM"预留边界；行为与拆分前一致 |
| 内存 | `GpuMemory` | `A650Memory` | ✅ | 写后读回一致、clean 后 GMU 可见 |
| GMU | `Gmu` | `A650GmuAdapter` | ✅ | `CM3_FW_INIT_RESULT=0x100`、`HFI_CTRL_STATUS.bit0=1` |
| 中断 | `GpuIrq` | `A650Irq`（轮询版） | ⚠️ 待接 | 状态位可见；**本内核已有 `armcpu_spi_attach`（UFS 在用），GPU 只是没接**；清位须用 `0x37` 而非 `0x201` |
| CP / Ring / Submit | `GpuCp` | `A650Cp` + `A650Ring` + `A650Submit` | ✅ | `rptr==wptr`、`CP_MEM_WRITE` 自检、fence 落 `memptrs+4`、`Timestamp` 递增 |
| BO 内存 | — | `service/A650BoArena` | ✅ | `Alloc/Map/Unmap/AllocMapped` + 句柄编码；**分配粒度 = 4 KiB 页**：`ValidateAlloc(bytes, align_log2)` 是唯一校验入口（`bytes` 非 0 且 4 KiB 对齐、`align_log2 ∈ [12,24]`），**绝不向上圆整**（客户端请求 `0x5000` 就分配 `0x5000`），快路径 `IOMallocContiguous` 的物理对齐按 `1<<align_log2` 推导（fl36 真机验证：`bytes=0x5000`、127 次 `BoMap`、0 次重叠）；官方口径见 `NativeAdrenoUserClient.cpp:250`。**归属粒度 = 连接实例**：`Entry.owner_client`（= `AGXDeviceUserClient *this`；`nullptr` = 内核内部缓冲，不随任何用户连接关闭回收），`SetOwner(handle, client, pid)` / `ReleaseAllFor(client, pid)` 一律按 `client` 比较（`!client → 0`），`owner_pid` 降级为仅日志——fl36 证明按 `pid` 回收会误杀同进程仍存活连接的 BO |
| 服务/ABI | `GpuService` | `A650Publish` + `A650UserClient` + `diag/A650Diag` | ✅ 20 方法 | 插件侧 `Query/GetDeviceInfo/…` 全 `Success` |
| Metal 发现 | — | `AGXAccelerator : IOAcceleratorES` | ✅ | `matching IOAcceleratorES -> 1` |
| ZAP | `GpuZap` | 未实现（可跳过） | ⏭ | 非安全模式 `RBBM_SECVID_TRUST_CONTROL=0` |
| `BoImport`(16) | — | 未实现 | ❌ | 返回 `Unsupported`，且**不在** `Query.flags` 宣告 |
| `SubmitManifest`(19) / `GetSurfaceGen`(20) | — | 未实现 | ❌ | 同上 |
| 多客户端 / 每进程页表 | — | 未实现 | ❌ | 当前单客户端、单一地址空间 |

---

## 3. 阶段机与真实启动序列

### 3.1 阶段表（设计意图，保留作对照）

| # | Stage | Phase | 动作 | 对应 kernel |
|---|---|---|---|---|
| 1 | PlatformData | Probe | 校验 DTB 数据完整性 | `adreno_of_get_power` |
| 2 | MapWindows | Probe | 映射 5+3+1 段窗口 | `ioremap` |
| 3 | PowerCx | Start | CX GDSC 上电 | `gmu_enable_gdsc(vddcx)` |
| 4 | Clocks | Start | GMU 时钟 + GPUCC | `gmu_enable_clks` |
| 5 | Firmware | Init | 解析 `a650_gmu.bin` 块表 | `gmu->ops->load_firmware` |
| 6 | Memory | Init | 四区域分配 + IOVA 契约 | `gmu_memory_probe` |
| 7 | SmmuMap | Start | 页表 + Map + CB 使能 | `gmu_iommu_init` |
| 8 | GmuColdStart | Start | RSC/PDC → 固件下载 → CM3 | `a6xx_gmu_fw_start` |
| 9 | HfiStart | Start | HFI 版本/性能表/BW 表/CORE_FW_START | `a6xx_gmu_hfi_start` |
| 10 | GxPower | Start | GX 上电（OOB + vote） | `oob_set(oob_gpu)` |
| 11 | IrqEnable | Start | GPU/GMU 两路中断 | `a6xx_gmu_irq_enable` |
| 12 | CpStart | Start | RB → SQE 基址 → `CP_SQE_CNTL=1` → `CP_ME_INIT` | `a6xx_start` + `a6xx_rb_start` |
| 13 | Publish | Start | 对外发布 | `_adreno_start` 返回 |

### 3.2 真实启动序列（实测通过，2026-12-03）

```text
GMU 冷启动(fw_init=0x100) → GX 上电 → CP 消费 ring(rptr==wptr)
  → CP_MEM_WRITE 自检(0x5AFE1234) → fence 落 memptrs+4(irq status bit20)
  → IOKit 发布 → AGXDeviceUserClient(20 方法)
  → BO arena(BoAlloc/BoCpuMap) → Submit(CP_INDIRECT_BUFFER) → WaitFence
  → ib_result=0xcafef00d（CP 取指 IB + 执行 + 写内存，闭环）
```

判定依据都在日志里：`cp: ib[0] … bytes=16 dwords=4`、`ring submit N dwords: consumed`、
`submit: IB words in memory = …`、`ib_result=0x…`。

### 3.3 与设计的偏离（按此收敛，不在未讨论时改动架构）

1. **主链路分裂**：设计以阶段机为唯一主链路，实际 `GpuDevice::StartGmu()` 自己排序列，
   阶段机只被 `Start()` 使用。→ 建议把 `StartGmu` 序列搬进阶段表，删掉并行实现。
2. **入口过多**：设计是 1 个入口 + stage 参数；实际 `package/Gpu/kernel/DaguGpuStubs.cpp` 分发多个 boot arg。
   → 与 §11.1 的解耦一起收。
3. **GX/OOB 语义双份**：`Gmu::OobSet`（恒 Unsupported）与 kit `A650GmuPowerGx`（内含 OOB）。
   → 择一。
4. **ZAP 不可行**：`a650_zap.*` 需 `subsystem_get` + SCM/PIL（PAS 0x0D 鉴权），XNU 侧没有。
   → 走非安全路径，ZAP 不作为 bring-up 阻塞项。

---

## 4. 入口与 boot arg

| boot arg | 语义 | 备注 |
|---|---|---|
| `gpu-addon=1` | 让内核安装/挂载 addon（§8） | **必须在 `kernel_args` 最前面**（1000 字节上限，见 §8.5） |
| `dagu-gpu-start=1` | 跑完整 GPU 启动链（当前主线） | `board.toml:218` |
| `dagu-gpu-probe=<level>` | 只读寄存器清单 | 诊断用 |
| `dagu-gpu-m1/m2/smr/smmuctx` | 历史分阶段探针 | 已被 `dagu-gpu-start` 覆盖 |
| `dagu-gpu-diag=<mask>` | 诊断输出掩码 | `DaguGpuEntry.cpp:54` |
| `dagu-gmu=<0\|1\|2>` | GMU cmd-db / SMMU dump | `package/Gpu/kernel/DaguGpuStubs.cpp` |
| `tu-debug=<opts>` | 覆盖 Turnip 选项（读 `/private/var/ngpu/tu_debug` 或此 arg） | 用户态，非内核 |

**教训**：boot arg 合并后总长有 **1000 字节上限**，超出会被截断成碎片并**静默失效**；
关键开关必须放最前面，写完后要看 `payload.json` 里 `kernel_args` 的**完整 token 边界**。

---

## 5. 关键协议

### 5.1 ABI v2（20 方法，`service/A650Abi.h`）

权威来源：`UniXNU/drivers/Adreno740/NativeAdrenoABI.h`（**不是**参考项目那份 16 方法的老 ABI）。

| 项 | 值 |
|---|---|
| 版本 | `kVersion = 2` |
| 方法数 | **20**（`Submit`、`BoAlloc/Map/Free/Import`、`Metadata`、`Queue`、`Timestamp`…） |
| `Submit` | **3104 B** = 32 + 24×128（`kMaxBuffers = 128`） |
| `DeviceInfo` | **64 B / 12 字段** |
| `BoMap` / `Metadata` / `SubmitManifest` | 32 B / 80 B / 4080 B |
| 打开类型 | `kPluginOpenType = 0x4147`（'AG'） |
| 校验 | 28 条 `static_assert` 钉死布局；长度检查用 **`!=`**，不接受"够大就行" |

**两条硬规则**（都踩过）：
1. **大记录不上栈**：`Submit`(3104 B)/`SubmitManifest`(4080 B) 只做长度校验后取指针，
   拷贝到 16 KiB 内核栈会 `panic: Invalid kernel stack pointer`。
2. **`extern "C"` 声明必须在文件作用域**，写在函数体内会 `expected unqualified-id`。

### 5.2 隧道协议（官方客户端与 Turnip 后端都用）

每次调用在 `structureInput` 前加 **8 字节头 `{0x4e544e4c 'NTNL', 方法号}`**，真实记录跟随其后。
客户端启动时用 `{魔法, 0xffffffff}` 扫描 selector（`0..255`），**第一个返回 0 的 selector**
被长期当作隧道入口（`NativeAdrenoUserTest.h:75-84,95-108`）。

**踩坑**：任何"无条件返回成功"的方法都会被探测选成隧道，随后所有真实调用被塞进它，
表现为"每个方法都返回 `kIOReturnBadArgument`"。方案：真实实现 + 严格长度校验。

### 5.3 mailbox（0xC0DE）

`clientMemoryForType(0xC0DE)` 返回一页，首 dword 为 `0x4d41494c 'MAIL'`，供
`IOConnectMapMemory64(0xC0DE)` 使用（`NativeAdrenoUserTest.h:81-87`）。
描述符要**缓存**：unmap 时本函数会被再次调用，必须给同一份描述符。

### 5.4 SetMetadata 文本回传

官方插件用 `SetMetadata`（handle 用伪值）把诊断文本写进驱动。
**实现要点：先记录文本，再校验 handle** —— 否则唯一的错误原因会被我们自己丢掉。

### 5.5 进度打点通道

插件用 `IOServiceOpen` 的 **type 高位**打点（`0x41470000 | value`），value 按 4 位十六进制
提出即为一条进度流（如 `6800 6801 6a3f 68f2 7fff …`）。已知码：`6800` 进入、`6801` 找到 Turnip、
`6802` 建出设备、`68f2` 无设备、`7fff` 文本流起始（后接 `0x70cc` 每字符）。
文本经 `streamText` 发送，**上限 63 字符**。

**这些打点会创建 user client（`calls=0`）**，与真实连接（`calls>0`）可清楚区分。

### 5.6 Metal 发现契约与沙箱

- 契约：`IOServiceMatching("IOAcceleratorES")` → 读 `MetalPluginName` / `MetalPluginClassName`
  → 加载 `/System/Library/Extensions/<name>.bundle` → `principalClass` 必须是 `_MTLDevice` 子类。
- 我方：`AGXAccelerator : IOAcceleratorES`（真继承，父元类符号用 `.set` 钉到审计地址），
  属性 `MetalPluginName="NativeAdrenoMetal"`、`MetalPluginClassName="NativeAdrenoMetalDevice"`。
- **时序陷阱**：`kIOServiceMatchedState` 在 `start()` 返回后才置位，`start()` 内自检必然为 0；
  验证要用 `addMatchingNotification`。
- **沙箱**：`IOServiceOpen` 的三道关卡都在 `newUserClient` 之外，驱动无法自救；
  现有 arch 层补丁用服务属性 `NativeSandboxGrantProcess`（白名单：`backboardd`,
  `iconservicesagent`,`Preferences`,`MobileSlideShow`，与参考项目一致）替代沙箱裁决。
  **`mediaserverd` 等不在名单内的进程被拒是预期行为，不是缺陷。**

---

## 6. 硬件与固件事实（踩过才认下的）

| 事实 | 证据 |
|---|---|
| GPU SMMU **只有 stage-1** | `ID0=0x4c017e06`(S2TS=0)、`ID1=0x20000005`(NUMS2CB=0) |
| SMR 必须含 **GPU 侧流**，否则 CP 取指 abort → 总线挂死 | 只登记 GMU 流时 `CP_SQE_CNTL=1` 立刻死机 |
| `CBn_FSR` 是**位标志 + W1C**，不是 ARMv8 的 FS 码 | `0x408` = `PF`(bit3) = permission fault |
| CP 取指是**非特权**访问 | 叶子需 `AP[1]=1`（`0xE43`）；GMU 侧保持 `0xE03`，全局改会让 `fw_init=0x0` |
| `CP_INDIRECT_BUFFER` 的 size 是**实际命令 dwords** | 传整块 BO → 尾部全 0 被当 type-0 → `CP_OPCODE_ERROR` |
| 提交前必须 `dsb sy` | 否则 CP 可能读到旧 IB |
| `IOMallocContiguous` 有**脏零行** | 分配后须 `flush_dcache64(phys,bytes,1)` |
| Turnip chip 编码 | `chip_id=(core<<24)\|(major<<16)\|(minor<<8)\|0xff`；`GPUId(650)=0x060500FF` |
| 固件事实 | `a650_gmu.bin` 41548 B / 16 块；`type=1` 区域声明、`type=7` persist；CM3 入口 = ITCM 0x0；版本在 DTCM `0x10007FDC` |

**GMU 冷启动寄存器顺序**（对照 `a6xx_gmu_fw_start`，`adreno_a6xx_gmu.c:1048`）：
`GENERAL_7=1`（CM3 retention）→ RSC/PDC ucode → ITCM/DTCM 块写 → `CM3_FW_INIT_RESULT=0`
→ `CM3_BOOT_CONFIG=2` → `HFI_QTBL_ADDR/INFO` → `AHB_FENCE_RANGE_0=0x80A008A0` → `CM3_CFG=0x4052`
→ `HFI_SFR_ADDR=chipid` → `PWR_COL_CP_MSG` → power_config → `CM3_SYSRESET=0` → poll `FW_INIT_RESULT==0x100`
→ GX vote/OOB → `sptprac=0x00778000` → `HFI_CTRL_INIT=1` → poll `HFI_CTRL_STATUS.bit0`。

---

## 7. 所有权与生命周期

- `GpuDevice` 独占所有 layer（`new` 后由 `Stop()`/析构释放），Board 只负责 `Make*`；
- 阶段机按 `reached_` 位图逆序回滚，只回滚真正到达过的阶段；
- **要发布给"之后才调用"一方的对象必须在堆/静态存储**：`dagu_gpu_start_run()` 里的
  `trace`/`board`/`device` 全部堆分配并**故意泄漏**（与内核同生命周期）。
  曾用栈对象导致 117 秒后 `gDevice` 悬空 → `panic: Kernel data abort, far=0x1`。
- 被引用持有的依赖要一起持久化（`GpuDevice` 持有 `GpuBoard&`/`GpuTrace&`）。
- 固件 blob 由构建期从 `package/Gpu/firmware/` 生成，运行期只读。

---

## 8. 用户态投递与信任

### 8.1 打包与载荷

| 环节 | 实现 | 依据 |
|---|---|---|
| 打包 | `make-gpu-addon.py` → `NGPUADD2`（约 8.9 MB，含 `addons/NativeAdrenoMetal.bundle/`、`bin/`、`daemons/`） | 上游脚本 |
| payload 携带 | `kernel.macho.gpuaddon`（`build-boot.sh` 的 `GPU_ADDON=` → `--gpu-addon`） | `UniXNU/scripts/unixnu/payload.py:214` |
| ADT 占位 | `/chosen/memory-map/GpuAddon`（16 字节 phys+size），缺失则 loader 返回 `EFI_COMPROMISED_DATA` | `unixnu/devicetree.py:375` |
| loader | 读 `<kernel>.gpuaddon` 并写 memory-map | `DarwinBoot.c:346,922-940` |

### 8.2 内核安装与挂载（实测可用）

`native_gpu_addon_install()` 把 addon 内**全部条目**写到 `/private/var/ngpu/<name>`
（`bin/`、`addons/`、`daemons/`、`wallpaper/`），随后 `native_gpu_addon_prepare()`：

```c
addons  → /System/Library/Extensions      （探测：NativeAdrenoMetal.bundle/Info.plist）
daemons → /System/Library/LaunchDaemons   （探测：org.blu-sharky.adrenoprobed.plist）
wallpaper → …
```

真机读数（`initWithTask` 里打印，晚于挂载才准）：
`extensions stage=5 status=0, daemons stage=5 status=0, files=10 written=0 failed=0 error=0`。

> **读数时机铁律**：`PublishAccelerator()` 在 ~38 s，addon 安装/挂载在 owner Data 卷挂载后
> ~75 s。在 publish 时读计数器只会拿到初始值（`files=-1/stage=0/status=-1`）。

### 8.3 信任包

`scripts/build-dagu-owner-trust.py` 在 Apple 模块（逐字节不变）**之前**插入 owner 模块，
包含 4 个 CDHash（插件、Turnip、官方 daemon、自建探针）；`build-boot.sh` 以
`--owner-trust-cache` 传入。header 大小 = `4 + 4*count`，条目 24 B，哈希须升序。

**"信任包里有 CDHash" 只解决"能不能执行"，不解决"能不能调用"**——后者看 entitlements。

### 8.4 daemon 启动的三条真相（本轮才查清）

1. **launchd 只加载它已知的 label**：自造的 `org.blu-sharky.adrenoprobed` **不会被加载**；
   官方 addon 的做法是**劫持系统已知标签**（`com.apple.bluetoothd`、`com.apple.iomfb_fdr_loader`），
   把 `ProgramArguments` 指向 `/private/var/ngpu/bin/adrenoprobed`。
2. **entitlements 不可缺**：`adrenoprobed-entitlements.plist` 里的
   `com.apple.security.iokit-user-client-class = [AGXDeviceUserClient]` 没有的话，
   打开我们 user client 会被 IOKit 直接拒绝；`ad-hoc` 签名也必须带。
3. **输出默认被丢弃**：plist 的 `StandardErrorPath=/dev/null`；诊断期改成 `/dev/console`
   （本机实测 userland stderr 能进内核日志），并在程序内双写 `/dev/console`。

### 8.5 投递相关的铁律

- **`gpu-addon=1` 必须在 `kernel_args` 最前面**（1000 字节上限，超出静默截断）；
- `kernel_args` 在 `payload.json` 里是**字符串**，不是列表；
- 官方 addon 里那两份"系统 plist 覆盖"不是环境变量注入，而是**运行自己程序的唯一途径**；
- 官方插件身份必须与内核属性一致：`MetalPluginName`/`MetalPluginClassName` = `Info.plist` 的
  `NSPrincipalClass`。

---

## 9. 用户态地层：从 runtime floor 到设备创建（历史 + 现状）

### 9.1 现象

插件（backboardd 等进程）连上我们后，每个缓存目录各尝试一次：

```text
OPEN type=0x4147 → Query → GetDeviceInfo → SetPriority → GetTimestamp → GetTimestamp → clientClose
（calls=11，方法集只有 [Unknown,Query,GetTimestamp,GetDeviceInfo,SetPriority]）
```

- `Query` 回 `abi=2 flags=0x2 max_bo=0x10000000`；`GetDeviceInfo` 回 `chip=0x60500ff`；
- 两次 `GetTimestamp` **递增**（如 `0x65c2050f → 0x65d39610`）；
- **没有 `CreateQueue`、没有 `BoAlloc`、没有第二次 `IOServiceOpen`**；
- 插件最终报 `no bundled Vulkan device meets the runtime contract: …`。

### 9.2 判据链（为什么能定性，且为什么排除了别处）

1. 那两次 `GetTimestamp` 位于 `tu_knl_darwin_load()` 的 **`if (result == VK_SUCCESS)`** 分支内
   （`tu_knl_darwin.cc:2662-2670`）⇒ `tu_physical_device_init` **成功**；
2. 其后 `result` 不再被改写（`:2679-2687`）⇒ 该函数必然返回 `VK_SUCCESS`
   ⇒ `vkEnumeratePhysicalDevices` **必然 SUCCESS**；
3. `darwin_device_init` 会重开连接（`tu_knl_darwin.cc:2344-2352`），但它是
   `if (!dw.open) { dw_open_connection(...) }` —— **这个等价性依赖"枚举结束时 `dw_close_connection()`
   已关连接"**（`:2679`，本 pin 成立；换 pin 需重验）。更要紧的是**措辞要准确**：
   本 boot 里 `type=0x4147` 实际打开了**两次**（124.46 / 141.61），两次都只有枚举方法集
   （`calls=11`、`[Unknown,Query,GetTimestamp,GetDeviceInfo,SetPriority]`）。
   ⇒ 正确结论是：**没有任何一次插件连接走出枚举方法集**，即没走到 `darwin_device_init`；
   **不能**说成"没有第二次 open"（那是错的），也**不能**单独据此断言"`vkCreateDevice` 未被调用"——
   `vkCreateDevice` 也可能在 `darwin_device_init` 之前（扩展/队列申请）失败，那条路径不产生 open。
4. 桥接层在枚举成功后、`Device::new` 之前还有一道 **`physical.check()`**（`NativeMetalBridge.rs:153`），
   缺项直接返回 ⇒ 与 (1)(2)(3) 完全自洽。

> **证据污染提醒**：插件二进制里**没有** `VK_ERROR_INITIALIZATION_FAILED` 这个字面量
> （ash 的枚举名不带 `VK_` 前缀，Debug 形如 `Vulkan { call: …, result: ERROR_INITIALIZATION_FAILED }`）。
> 从打点流解码出的"字符串"必须先用 `strings` 反查字面量，否则会把两个进程的错误混读。
> 实测同一份日志里两行文本分属不同进程：`PUB no device: no bundled…`（打开成功者，floor 拒绝）
> 与 `no-device Vulkan devices: Vu~ROR…`（`mediaserverd` 被沙箱拒，枚举失败）。

### 9.3 根因

| 环节 | 代码 |
|---|---|
| floor **无条件要求** `storageBuffer8BitAccess` | `metal2vulkan-runtime/src/floor.rs:536`；`decide()` 里 `REQUIRED.iter()` 缺一项即 `BelowFloor`（`:1342-1353`） |
| Turnip 直接取设备表 | `tu_device.cc:505` `features->storageBuffer8BitAccess = pdevice->info->props.storage_8bit;` |
| 该位**只有 a7xx 为真** | `freedreno_devices.py:747` 起 `a7xx_base`，`:771` 才 `storage_8bit = True`；**A650 = a6xx_gen3 ⇒ false** |
| ABI 无开关可覆盖 | `NativeAdrenoABI.h:48-53` 的 flags 仅 HostImport/OwnedCoherent/MemoryPressure/SubmitManifest/StatusPage |

⇒ A650 在**当前 pinned 的 metal2vulkan runtime** 上**必然**被 floor 拒绝，与我们的驱动无关。

> **证据强度必须说清**：上表是**静态代码事实**（这一项必然缺），但**日志无法证明"缺项只有这一项"**——
> 插件的输出在 `PUB no device: %.40s`（`NativeAdrenoMetalPlugin.mm:743`）处截断到 40 字符，
> 恰好停在 `no bundled Vulkan device meets the runti`；`streamText` 又只发 63 字符。
> 而 `decide_for()` 是**收集全部缺项**后一次返回（`floor.rs:1336-1383`），同一份 refusals 里
> 还可能含 `DEVICE_EXTENSIONS`、17 条 limits、time domains、版本下限。
> ⇒ **补掉一项后可能立刻暴露下一项**，因此下次必须"一次拿到全量缺项"，而不是逐项试。

### 9.4 方案与边界（已决策并实施：走 V0-b）

> **状态（2026-12-04）**：本节保留为决策依据与备选方案记录。**实际采用的是 V0-b**——设备仓自建
> 桥接/插件变体（`scripts/build-dagu-bridge-variant.py`、`build-dagu-plugin-variant.py` +
> `patches/dagu-metal2vulkan-floor-a6xx.patch`），框架仓与子仓零改动。结果见 §9.5。

**先明确仓库边界**（这决定了"能不能在设备仓解决"）：

| 对象 | 归属 | 能否在我们仓改 |
|---|---|---|
| 补丁**内容** `bridge/patches/0015-*.patch` | `drivers/AdrenoMetal` **子仓**（`.gitmodules`，pin `a4f768f`） | 否（上游子仓） |
| **启用**该补丁的一行 | `UniXNU/scripts/build-adreno-metal-bridge.py:34-49` 的 `PATCHES` 列表（硬编码 14 个名字），`:64-67` 还要求源码树等于「pin + 14 条」 | 否（框架仓，铁律 1） |
| 用**自建**产物替换 addon 里的 bundle | 设备仓（`ADRENO_PLUGIN_DIR` + `make-gpu-addon.py`） | **可以** |

**改动点**（已验证语义正确）：把 `floor.rs:536` 的 `storageBuffer8BitAccess` 从 `REQUIRED` 移到
`:668` 的 `OPTIONAL`；`decide_for` 的 OPTIONAL 循环（`:1394-1397`）只"报告了就启用"。
连带：`tests/floor.rs:586-589` 的对应用例要同步删，否则 `cargo test` 红。
降级后果是**正确的**：能力位变 FALSE → 不声明 u8 窄视图（`derive.rs:186`）→ 走 word 组合
（`memory/views.rs:6-11` 明说合法）；全仓无 "feature required" 错误分支 ⇒ 不会因此产生翻译错误。

**floor 会被校验两次**：桥接预检 `NativeMetalBridge.rs:153` + `Device::new` 内部 `device.rs:581`。
只改前者，失败串会从 `runtime floor:` 变成 `device creation:`，`vkCreateDevice` 依然不发生
⇒ **必须改 floor 本身**。

| 方案 | 做法 | 代价/风险 | 合规 |
|---|---|---|---|
| **V0-a（最快，需授权）** | 临时改 `UniXNU/` 两处（`.cache` 里加 2 行 + `PATCHES` 加 `0015`），验完 `git checkout` 还原并确认 `git -C UniXNU status` 为空 | 一晚一次真机；**会短暂违反铁律 1**，须用户明示 | ❌ 需授权 |
| **V0-b（严格零改动）** | 设备仓脚本把检出拷到 scratch、打补丁、自己 cargo 出 `.a`，重建 bundle 后经 `ADRENO_PLUGIN_DIR` 走 addon 通道 | 工作量一档（要自建 bridge/plugin 构建） | ✅ |
| 正式化 | 子仓 PR `0015` + 框架 PR 那一行 | 慢但干净 | ✅ 上游 |
| 降 pin | 目标版本**不可知**（shallow 克隆只有 `87a869f`，参考项目无 pin 文件） | 不可行 | — |
| 让 Mesa 谎报 `storage_8bit=True` | 两级框架改动 + 整条 Turnip 重编；a6xx 硬件能否用 R8 描述符做 `isam` **未确认**，失败形态是静默错误像素 | 收益≈0（floor 照样还有别的项） | ❌ |

### 9.5 已解决：floor 与页表容量（2026-12-03 晚）

| 问题 | 现象 | 解决 |
|---|---|---|
| runtime floor 拒绝 | `no bundled Vulkan device meets the runtime contract: …`，`vkCreateDevice` 不出现 | 设备仓自建桥接变体，把 `storageBuffer8BitAccess` 从 `REQUIRED` 移到 `OPTIONAL`（`patches/dagu-metal2vulkan-floor-a6xx.patch`，§9.4 V0-b） |
| 6 MiB BO 映射失败 | `map refused by smmu (r=6)`；同地址 8 KiB 成功、6 MiB 失败 | `GetL3 slots exhausted` —— 页表只有 16 个 L3（窗口 128 MiB 需 64 个）；改 `kL3Slots=96`，池大小由槽位推导 |

真机结果（`boot-p1-20261203-2115`）：`vkCreateDevice` 发生，**10 个进程**各自建出设备，
`BoAlloc 85 / BoMap 80 / BoCpuMap 66`，含成功映射的 6 MiB 大 BO。

### 9.6 当前两个阻塞

**① BO 归属与关闭回收（已实现；fl36 起粒度改为连接实例，待 fl37）**
- 事实：`BoFree` 调用次数 **0**；`kMaxBo = 128` 是**全局单 arena**；
- 后果（fl03）：多进程逐个建设备时一路累积，到 273 s 时 `BoAlloc -> NoMemory (0xe00002bd)`；
- 已做：GAP-07 按归属记账并在 `clientClose`/`free` 统一 Unmap + Free。**fl36 订正**：归属必须是
  **连接实例**（`Entry.owner_client` = `this`；`nullptr` = 内核内部缓冲），不能是 `pid` —— 按 pid 回收时，
  同进程的 0-call 短连接（`open#6` `0x41476814`）关闭会误杀长连接（`open#5` `0x4147`）的 BO，
  导致 `backboardd` `SIGABRT`（§11.4 GAP-07）。代码已修 + host PASS，**待 fl37**；
- 仍待做：每 client 一份 arena / 每进程地址空间（GAP-22）。

**② 建完设备后没有 `Submit`**
- 方法集长期只有 `[Unknown, Query, BoAlloc, BoMap, BoCpuMap, GetDeviceInfo, SetPriority]`，
  从无 `Submit`/`WaitFence` ⇒ 插件停在管线/着色器准备阶段，或卡在缓存目录（真机有 2 次
  `deny … m2v` 写拒绝）。
- **已排到两个候选**（`_work/reports/gpu-audit/metal-contract.md`）：
  - **C1**：客户端先用 `0x401` 做写组合（WC）自测 run，而我们对 BO 映射强行 `|= kIOMapInhibitCache`，
    把 WC run 扭成缓存化 ⇒ 自测失败 ⇒ 门禁（两次 `runTest` 都 `verified==4` 才进 Turnip 阶段）关死；
  - **C2**：与阻塞①同源——arena 耗尽后 `BoAlloc` 失败，后续建管线失败并反复重试。
  - **证伪方法**：只修一个、单独回归一次，看方法集是否出现 `Submit`。
- 历史现象：`pid=248` 曾开 **64 次**连接，符合"反复重试"形态。

---

## 10. 排障手册（日志关键字 → 含义 → 判读）

| 关键字 | 含义 | 判读 |
|---|---|---|
| `published: NativeAdrenoGpu` | 服务发布（约 38 s） | 只看有没有，不看早晚 |
| `matching IOAcceleratorES -> N` | Metal 发现契约是否达成 | 必须是 `1`，`first=AGXAccelerator` |
| `registry property read[7]: MetalPluginName` | Metal 在读插件名 | 之后应出现插件加载 |
| `ATTEMPT#N pid=…` | user client **创建尝试**（含被拒的） | 与 `OPEN` 数量差 = 创建失败次数 |
| `OPEN pid=… type=… this-pid-open#N` | 连接建立，按 pid 计数 | `type=0x4147` 是真实连接；`0x4147xxxx` 是打点 |
| `##### OPEN #2 … DIFFERENT TYPE (device create)` | **同 pid 第二次插件连接** | 只对 `type=0x4147` 打（进度打点被排除）。判读看**方法集**：仍只有枚举 5 方法 ⇒ 还是枚举重试；出现 `BoAlloc/BoMap` ⇒ 已进 `darwin_device_init` |
| `enter/exit <方法> -> 0x… Success` | 每方法返回码 | 全绿说明层级不在 user client |
| `CLOSE how=… life=… calls=… methods=[…]` | 连接关闭与方法集 | `calls=0` 是打点；含 `CreateQueue/BoAlloc` 说明走远 |
| `bo alloc handle=…` | BO 分配 | 设备创建之后才会出现 |
| `gpu addon: extensions stage=… status=…` | addon 安装/挂载结果 | `stage=5 status=0` 为成功（**必须在挂载后读**） |
| `deny(1) iokit-open-user-client` | user client 级沙箱拒绝 | 进程不在白名单（`mediaserverd` 属预期） |
| `deny(1) iokit-open-service` | **服务级**沙箱拒绝 | 这种驱动侧**永远没有日志**，只能从 dmesg 看 |
| `panic: Invalid kernel stack pointer` | 内核栈溢出 | 检查是否有大记录被拷到栈上 |
| `panic: Kernel data abort … far=0x1` | 空/悬空指针 | 检查发布给异步方的对象是否堆分配 |

---

## 11. 技术债与待办

### 11.1 GPU ↔ UFS 解耦（P0/P2 已完成，2026-12-03）

**解耦前**有三层耦合：**链接载体**（GPU 目标文件塞进 `libShengUfs.a`）、**符号依赖**
（`NativeUfs.cpp` 里 4 个 GPU `weak_import`）、**执行时机**（GPU 初始化跑在 UFS 的
`startRoot` 线程里）。现在三层都已断开，见下表。

| 阶段 | 状态 | 落地方式 |
|---|---|---|
| **P0 符号解耦** | ✅ 完成 | `package/Gpu/kernel/DaguPlatformLateInit.cpp` 提供唯一中性符号 `dagu_platform_late_init()`；`NativeUfs.cpp:3130-3136` 只 weak_import 它，**不再出现任何 `dagu_gpu_*` / `dagu_gmu_*`** |
| **P2 链接解耦** | ✅ 完成 | 两个归档脚本加 `--no-carrier`（不再往 `libShengUfs.a` 里 `ar r`）；GPU 改由框架既有挂钩 `XNU_EXTRA_LD_ARCHIVES`（`build-xnu-4k-baseline.sh:793`）以 `-Wl,-force_load` 独立链接：`libDaguA650Gmu.a`（1.82 MB）+ `libDaguAccelerator.a`（0.22 MB）。**未修改框架仓** |
| **P1 执行时机** | ✅ 完成 | `package/Gpu/kernel/DaguGpuBringUpService.cpp`：`DaguGpuBringUpService : IOService`，`start()` 调 `dagu_gpu_bring_up()`；`dagu_platform_late_init()` **只做登记**（`gIOCatalogue->addDrivers`）。GPU 初始化在 **IOKit 的 `start()`** 里跑。`package/DaguGpuStubs.cpp` 已搬进 `package/Gpu/kernel/` |
| **P1b 触发源解耦** | ✅ 完成 | 新增设备层补丁 `patches/xnu/dagu-gpu-bringup-register.patch`：`bsd_init.c` 在 `vfsinit()` 之后 weak 调用 `dagu_platform_late_init()`。**`NativeUfs.cpp` 里已没有任何 GPU/中性钩子的代码引用**，存储驱动与图形子系统彻底无关 |

**验收（实测）**：
```
ar t build/sheng-ufs/libShengUfs.a | grep -c "A650|DaguGpu|AGX|PlatformLate"  → 0
nm kernel.macho | grep dagu_platform_late_init                                → 1
nm kernel.macho | grep dagu_gpu_start_run                                     → 1
nm kernel.macho | grep A650BoArena…                                           → 有（force_load 生效）
```
**P1b 之后的边界**：触发登记的代码在内核初始化（`bsd_init.c`，设备层补丁），
UFS 只把它原本那段位置留成注释说明。三层耦合（符号/链接/执行时机）与触发源全部断开；
GPU 的初始化时机由 IOKit 匹配 `IOResources` 后决定。
**注意时序**：GPU 启动从"UFS 线程内"改到"IOKit `start()`"，首启时 `published: NativeAdrenoGpu`
的时间会变化；下次真机先确认 `DaguGpuBringUpService::start(provider=IOResources)` 这一行出现。

### 11.2 内核侧缺口

- [ ] **BO 归属与关闭回收**（当前全局单 arena、`BoFree` 从不被调用 ⇒ 多进程必然 `NoMemory`）
- [ ] 追踪"为什么没有 `Submit`"（管线缓存目录被沙箱拒、或客户端在反复重试）
- [ ] `BoImport`(16)：需要它才能在 `Query.flags` 宣告 `HostImport`（参考项目已实现）
- [ ] `SubmitManifest`(19) / `GetSurfaceGen`(20)
- [ ] `Status` 计数器目前恒 0（faults/suspends）
- [ ] `SetPriority` 只记账，未真正参与调度
- [ ] 多客户端 / 每进程 GPU 页表（当前单客户端、单一地址空间）
- [ ] SMMU `Unmap` 与 TLBIALL 的并发安全复核
- [ ] ZAP（PAS 13，非安全模式可跳过）

### 11.3 用户态/构建

- [ ] `glslc`/`spirv-val` 仍是本地 shim（跳过 `-O` 与结构校验）
- [ ] Turnip 选项：参考项目设 `NativeTurnipDebug`/`NativeMetalWithhold`，我们未设（当前插件不读）
- [x] ~~`package/GpuProbe` 探针 daemon~~ —— 已**移除**（2026-12-03）：五道检查全过仍零输出，
  且它靠劫持 `com.apple.bluetoothd`/`com.apple.iomfb_fdr_loader` 启动、会顶替这两个系统服务，
  不适合留在产品 addon 里。现有取证由内核侧日志体系（§10）与插件侧 `SHENG_DIAG` 覆盖。

### 11.4 重构（低优先级）

**已升为主线（用户拍板"先架构后填充"）**，依据 `_work/reports/gpu-audit-master.md` 的骨架与行动项：

- [x] **SK-01** 拆 `cp/A650Cp` → `cp/`（init/控制）+ `ring/A650Ring`（传输）+ `submit/A650Submit`（提交协议）+ `cp/A650Pm4.h`（共享 PM4 编码）——真机验证通过（`_work/reports/gpu-audit/sk01-verify.md`）
- [x] **SK-02** 拆 `service/A650Accelerator.cpp`（1196 行/9 职责）→ `A650Publish` + `A650UserClient` + `diag/A650Diag` + 三个头文件——真机验证通过（`sk02-verify.md`）
- [x] **SK-03** 建 `vm/A650Vm` 接缝（当前纯转发，行为不变）——真机验证通过（`sk03-verify` 与 SK-02 只差 1 处行序）
- [x] **SK-04** 删零调用死代码（2026-12-04）：`DaguGpuStubs` 两个空壳探针（`power/smmu_probe_run`）+ `A650BootArgs.{h,cpp}`（结构化解析器，生产代码只走 `PE_parse_boot_argn`）+ `DaguTrace::Note`（含 `GpuTrace` 纯虚与两份 override）+ `A650GmuAdapter::CleanRegion`；`descs_` 与 `Window::Tcu/PdcSeq` 经复核**仍在用/属平台数据登记**，保留
- [x] **SK-05** 修注释与实现矛盾（2026-12-04，**仅注释行**）：`A650Irq.h`（"本端口没有 GIC"已过时 → 写明 `armcpu_spi_attach` 已存在、UFS 在用、三条接线约束、清位须用 0x37）、`A650Power.h`（"全部已接线"→ 如实写 `GxOn` 恒 Unsupported / `GxOff` 空 / RscInit 实际在 GMU 阶段 3）、`A650KernelIo.h`（eight → twelve）、`A650GmuAdapter.cpp`（four slots 说明）、`A650SmmuPageTable.h`（16 槽位已过时）、RSC 注释自相矛盾、`SptpracEnable` 论证**经复核为正确**（守卫在调用点 `adreno_a6xx_gmu.c:1152-1156`，审计此条判断被推翻）
- [x] **fill 第一批**（2026-12-04，5 份补丁已落地、host PASS、BUILD=0、待真机）：
  `GAP-01` BoMap 句柄先校验后索引 + 窗口改减法校验；`GAP-02` `WaitFenceTimeout` 改 `absolutetime_to_nanoseconds` + 钳制；
  `GAP-13a` 清位改 `RBBM_INT_CLEAR_CMD(0x37)`、删两处 `0x823` 写、补 `HANG_INT_CNTL(0x1f)`；`GAP-04` 移植 hwcg 49 项表；
  `GAP-17` DeviceInfo 五字段（gmem `0x120000`/swizzle 6/macrotile 1/uche_trap_base/chip_id `0x06050002`）
- [ ] **fill 后续**：`GAP-03` Submit 异步化（P0，需先有 Job 表 + 中断）、BO 归属与回收、页段池、真中断接线（GIC）、每客户端 VM、DCVS/DDR 投票、诊断加固
- [x] **日志节流（2026-12-04）**：逐调用 `enter/exit` 日志默认关闭，boot arg `dagu-gpu-verbose=1` 打开（失败返回码仍一律打印）。原因：真机 msgbuf 只能存约 95 秒（1956 行/30s→125s 实测），插件在 149s 才工作的关键窗口抓不到——**日志过密反而妨碍诊断**
- [x] **GAP-07 BO 归属与关闭回收（2026-12-04，fl04；fl36 升级为“连接实例归属”）**：`A650BoArena` 增加归属字段 + `SetOwner/ReleaseAllFor`；`BoAlloc` 成功即登记归属，`clientClose`/`free` 统一释放。**fl04 真机证据**：fl03 里 8 个客户端各约 16 个 BO 后 128 槽耗尽，`BoAlloc -> NoMemory (0xe00002bd)`，客户端拿不到缓冲 ⇒ 建不了管线 ⇒ 从不提交。**fl36 订正归属粒度**：原先按 `owner_pid` 归属/回收，但同一进程会先建长寿命连接 `open#5`（`0x4147`，持有全部 BO）再反复开关 0-call 短连接 `open#6/#7/#8`（`0x41476814 / 0x41476802 / 0x41476803`），短连接的 `clientClose` 因此把长连接的 BO 全部退掉 ⇒ 长连接 `BoCpuMap/BoMap` 得 `BadArgument`（`unknown handle`）⇒ `backboardd` `SIGABRT`（`xstat=0x6`，`msgbuf :2094/:2107/:2122/:2174`；pid=155 同型 `:2648/:2660/:2699/:2707`）。⇒ 归属/回收改为按**连接实例 `this`**：`Entry.owner_client`（`nullptr` = 内核内部缓冲，`ReleaseAllFor(nullptr)` 直接返回 0）、`SetOwner(handle, client, pid)`/`ReleaseAllFor(client, pid)`，`owner_pid` 仅日志；`Busy`（延迟释放）分支同时清 `owner_client/owner_pid` 并置 `orphaned`。代码 + host PASS，待 fl37。多客户端/每进程 arena 仍是后续 GAP-22
- [x] **F1 修复（2026-12-04，devcreate-audit 发现的安全缺陷）**：`clientClose` 立即 `IOFreeContiguous` 会在用户 PTE 仍存活时释放物理页（UAF）。改为：`Free` 检查 `descriptor->getRetainCount() > 1` 时返回 `Result::Busy`；`ReleaseAllFor` 遇 Busy 只摘归属并标 `orphaned`（deferred）；新增 `ReapOrphans()` 在 `Alloc` 入口安全回收。新增 `Result::Busy` 枚举值
- [x] **错误码契约（2026-12-04，fl34，E1）**：ABI 边界的错误码是**契约**，不是"随手挑一个"。Turnip 的 `BoFree` 只把 `kIOReturnBusy` 当"稍后重试"（`tu_knl_darwin.cc:752-753` → `VK_NOT_READY`，由 `:956-958` 重排），**其它任何码都走 `:754 vk_device_set_lost("deferred BoFree failed")`**。我们此前把 `A650BoArena::Free` 的 `Result::Busy`（正常的延迟释放，见 F1）和所有失败一起映射成 `kIOReturnBadArgument` ⇒ **一次正常的延迟释放被升级成设备丢失**。现改为 `Busy → kIOReturnBusy`，其余仍 `BadArgument`。原则：内部状态机的"暂时不能做"必须在 ABI 边界翻译成客户端的"可重试"语义
- [x] **iova 重叠策略（2026-12-04，fl34，C6'）**：**永远拒绝**，不提供"同页放行"特例。理由（`va-audit` 审计 + fl34 真机）：① Turnip 的 VA 树只从"洞内部"取址（`:639/:635/:656/:642`），树自洽时不可能产生重叠；② 全后端**没有 iova suballoc**（`BoMap` 只有 `:1184`/`:1268` 两个调用点，iova 从不从别的 BO 派生）；③ 即使物理页相同也不安全——`Free()` 是按整笔 BO `smmu_->Unmap(e.iova, e.bytes)`，父 BO 先释放会清掉子 BO 重叠的那几页，而客户端仍认为已映射 ⇒ GPU 访问未映射页。真机 `same_pages=0` 进一步证明两笔 BO 物理页不同。⇒ 重叠只能说明**客户端 VA 记账与内核不一致**，把它变成可见失败是唯一可诊断的行为；拒绝日志打全 `overlap=0x…, same_pages=%u`
- [x] **BO 4 KiB 粒度契约（2026-12-04，G1，待 fl35）**：`A650BoArena` 取消 `kAllocAlign = 0x4000` 与 `AlignUp` 静默膨胀，新增单一校验入口 `ValidateAlloc(bytes, align_log2)`，与官方 `NativeAdrenoUserClient.cpp:250-252` 一致要求 `bytes` 非 0、4 KiB 对齐且 `align_log2 ∈ [12, 24]`，快路径 `IOMallocContiguous` 改用 `1ull << align_log2`（本机 `ARM_PGBYTES=4096`、`IOLib.cpp:848-872` 支持 4 KiB 对齐）。此前把 `0x5000` 圆整为 `0x8000` 正是 R1 `overlap=0x3000` 的真正根因
- [x] **心跳（2026-12-04）**：`board.toml` 加 `dagu-watch=1`，BootLog 每 5 秒打 `[dagu] beat t=… rounds=…`，用于区分"内核安静"与"内核挂死"
- [x] **GAP-09 物理连续性（2026-12-04，fl06；**归因已订正**）**：曾据 `vm_page_find_contiguous(num=1536): found 0 pages` 推断"我们的 6 MiB BO 分配失败导致不提交"。**fl06 真机证伪**：同一启动里我们自己那几枚 6 MiB **全部走快路径成功**（`alloc … pa=0xde804000 bytes=0x600000`），`found 0 pages` 出现在相邻时刻但**归属别的子系统**（我们 0 次 `fragmented`、0 次 `BoAlloc NoMemory`）。⇒ 分片分配作为**健壮性改进保留**，但它**不是**"从不 Submit"的原因。实现：`Alloc` 保留连续快路径，失败时按 **2 MiB→256 KiB→64 KiB→4 KiB** 贪心拆段；`Map` 多段时逐段 `MapUnpriv` 并在失败时回滚；`Free` 逐段释放；`BuildDescriptor` 用 `withAddressRanges(task=nullptr)`（`kIOMemoryTypePhysical64`，`IOMemoryDescriptor.cpp:1766-1770`）
- [ ] **fill 第二批（其余部分进行中）**：`GAP-10` 缓存模式——停止在 `clientMemoryForType` 里强行 `|= kIOMapInhibitCache`，改为如实传递客户端选择并记录（Turnip 按 `OwnedCoherent` 选 `kIOMapCopybackCache` 0x300，我们 OR 0x100 后变成 0x400 WriteCombine，**等于静默改掉了客户端要的缓存语义**）。真兑现 `OwnedCoherent` 还需提交前 clean/invalidate（见 GAP-10 全文）
- [ ] B1–B3 电源/HFI/固件的规划移植；C1 构建去外部 kit；C2 测试覆盖

**骨架判据**：skeleton 阶段只允许"代码位置变化"，因此每步都以**符号集合守恒** + 真机 bring-up 日志逐行 diff 为验收（见两份 verify 记录）。

---

## 12. 变更记录

| 日期 | 变更 |
|---|---|
| 2026-12-05 | **M3.7 前端补丁 + M4 前置内核缺陷全清，构建 fl40（`0100563f`）**。三路只读审计发现：① `j716f` 在已有 `sRGB` 下仍撞 `Pb3a8/luma_boost_lph`，真正解封是前端 `550..555→RGBA16Float` + iOS 17 `pipelineLibrary:` SPI + `renderStderr=false`；② `floor.rs:298-302` 硬要求 `SHARED_MEMORY`，故 **GAP-10 必须保留 `kParamsOwnedCoherent` 并兑现 SMMU WB-IS 叶子**（`MAIR0=0x0000ff44` 小端 Attr1=`0xFF`）；③ `A650Cp::HwInit` 缺整套 UBWC/UCHE/CP_PROTECT，`SubmitIbs` 每次清零 `memptrs.fence` 破坏单调性，`CP_RB_WPTR` 缺 GMU fence 重试，`A650Smmu.cpp:149` 有 `root[0x1fe]` 并发踩写。三路并行子代理落地全部修复（`UniXNU/` 零改动），整机编译 + `verify-boot-artifacts: OK` + host 单测 PASS，发布 `boot-fl40-20261205-0346.img` |
| 2026-12-05 | **里程碑 A5 真机通过（fl44 `untagged-044554`）**：`OwnedCoherent → wb=1,share=3 (leaf=0xf47)` 硬件 IO 一致生效，`153.821 s` `backboardd` 首个真实 Metal/Vulkan IB（`0x70a36000`, 4420 B/1105 dwords）在 Adreno 650 上 **207 µs** 消费完成、`WaitFence fence 2` 1 poll 回信号、`GetStatus faults=0 suspends=0`、BO 干净回收；零超时零崩溃。284 s 导出时 `containermanagerd` 仍在 `smp=0` 扫描容器，进入 A6 首帧验证 |
| 2026-12-05 | **fl43 历史性跨过 M3.7 并到达首次客户端 `Submit`；定位 `BoMap` 缓存失配并构建 fl44（`f86e8683`）**。`fl43` 真机 `crashed: backboardd = 0`、0 panic、0 SMMU fault（`cb0_fsr=0x400`），苹果 logo 消失由合成器接管（4 次 `1600×2560` swap），`167.252 s` 收到 `backboardd` 首次 `SubmitIbs(0x70c36000, 4420B, 1105 dwords)`，执行到第 672 dword（`rem=433`）报 `cp_int=0x1`（`CP_OPCODE_ERROR`）并超时。根因：`tu_knl_darwin.cc:1266` 固定传 `wb=0,share=2` 而 `tu_knl_darwin.cc:1325` 因 `kParamsOwnedCoherent` 以 `kIOMapCopybackCache` 映射 CPU；我方 `A650UserClient.cpp:713` 未像 `NativeAdrenoUserClient.cpp:342-344` 一样把自有 BO 提升为 `wb=1,share=3`（`leaf=0xf47` WB-IS），导致 GPU 绕过 CPU D-cache 读到旧 DRAM。已修 `A650UserClient.cpp` + `A650Cp.cpp`（`kHangDetectCycles 0x3ffff→0x1fffff`），构建 **fl44（`f86e8683`）**，`verify-boot-artifacts: OK`，host PASS |
| 2026-12-05 | **fl38 二次真机：偏好路证伪，真因是显示色域；改 sRGB 构建 fl39**。`Start over (data-reset)` 后 fl38 完整开机（`untagged-222117`，245 s，内核零错：`204 OPEN/81 Alloc/79 Map/82 BoCpuMap/map refused=0`），但 `crashed: backboardd`=6；新 `.ips`（`backboardd-…160434.00011.ips`）终止原因与 fl37 逐字相同。`.ips` 的 `location` 显示拒绝被定位到 `luma_boost_lph` 的**参数**并系到 `Color(0)` ⇒ 是 **XR10 附件上的 framebuffer fetch**（`fragment/color.rs:156`），不是描述符/格式选择本身。偏好已写对（从 `payload.img` 抽 seed 验证三键均 False）但无效 ⇒ 改 `ADT /product/artwork-display-gamut` 由 `P3` 为 `sRGB`（`board.toml`），建 `fl39`（ADT 已抽包验 `sRGB`） |
| 2026-12-04 | **fl37 验证 G2 通过；`.ips` 定位 `QuartzCore` `'b3a8'` 崩溃并修复 `seed-data-dagu-prefs.py`（fl38）**。fl37 跑 `771 s` 内核 GPU 方法零报错；3 份 `backboardd-*.ips` 证实崩溃位于 `create_pipeline_state`（`'b3a8'` `luma_boost_lph`），当时归因于 `seed-data-dagu-prefs.py:39` 错用 `'backboardd'` 域名（后被 fl38 证伪为**非充分**：偏好不是色域开关），已改为 `'com.apple.backboardd'` 并置三键 `False`，构建 `fl38` |
| 2026-12-04 | **G2：BO 归属/回收从 `pid` 升级为连接实例 `this`（fl36 定因）**。fl36 显示 G1 已生效（`0x5000` 原样分配、127 次 `BoMap`、0 次重叠），但每次 `backboardd` 在长连接 `open#5`（`0x4147`）之后开关 0-call 短连接 `open#6/#7/#8`（`0x41476814/802/803`）时，按 `pid` 的 `ReleaseAllFor` 会把长连接的 BO 全部退掉 ⇒ 长连接 `BoCpuMap/BoMap` 报 `BadArgument`（`unknown handle`）⇒ `SIGABRT`（`xstat=0x6`）。同步：§0 一句话与「当前阻塞」、§2 的 BO 内存行（新增「归属粒度 = 连接实例」契约）、§11.4 的 GAP-07 条目（写明 fl04 → fl36 的粒度升级）、§9.6 阻塞①（标注已修待 fl37） |
| 2026-12-04 | **修正 BO 4 KiB 粒度契约（G1）**：取消 `kAllocAlign = 0x4000` 静默圆整，改由 `ValidateAlloc` 严格校验 4 KiB 对齐、按 `1<<align_log2` 传物理对齐（解决 R1 `0x5000→0x8000` 重叠根因）。同步：§2 的 BO 内存行补全“粒度 4 KiB、绝不圆整”契约；§0「当前阻塞」改写为 R1 并标出 **`GAP-10` 是 `BoMap` 通过后（M4）的下一道拦截点** |
| 2026-12-04 | **补两条契约级决策**：错误码契约（E1，`Busy → kIOReturnBusy`）与 iova 重叠策略（C6'，永远拒绝、不做同页特例）。同时把"设备创建后 backboardd 崩溃"的旧定性更正为"**客户端主动关闭**（`stat=2 SRUN`）"，理由见 `PLAN.md` §3 |
| 2026-12-03 | **重写本文**：原文把"设计态"与"现状"混在一起，且多处过时（16 方法 ABI、已完成的待办、废弃的断点表）。本次按"现状优先"重组，新增 §0 一页读懂、§5 协议、§8.4 daemon 真相、§9 阻塞定性、§10 排障手册。 |
| 2026-12-03 | ABI 从老 16 方法移植到官方 **v2 / 20 方法**（`A650Abi.h` 28 条 `static_assert`）；`Submit` 改指针不拷栈。 |
| 2026-12-03 | 隧道协议 + `0xC0DE` mailbox 落地，`kIOReturnBadArgument` 风暴消失。 |
| 2026-12-03 | `AGXAccelerator : IOAcceleratorES` 真继承发布成功，`matching IOAcceleratorES -> 1`。 |
| 2026-12-03 | addon 投递 + 两处挂载 + owner 信任包接通；实测 `stage=5 status=0 files=10`。 |
| 2026-12-03 | 阻塞定性与根因：metal2vulkan runtime floor 要求 `storageBuffer8BitAccess`，A650 无（§9）。 |
| 2026-12-03 夜 | **绕过 floor**：设备仓自建桥接变体（`patches/dagu-metal2vulkan-floor-a6xx.patch` + `scripts/build-dagu-bridge-variant.py` + `build-dagu-plugin-variant.py`），`vkCreateDevice` 首次发生（§9.5）。 |
| 2026-12-03 夜 | **页表 L3 扩容**：16 → 96（窗口 128 MiB 需 64 个），6 MiB BO 映射通过（§9.5）。 |
| 2026-12-03 夜 | **GPU↔UFS 解耦三层完成**：中性钩子 `dagu_platform_late_init()`、`--no-carrier` + `XNU_EXTRA_LD_ARCHIVES` 独立归档、`DaguGpuBringUpService` 在 IOKit `start()` 里跑 bring-up；`DaguGpuStubs.cpp` 搬入 `package/Gpu/kernel/`（§11.1）。 |
| 2026-12-03 夜 | 当前阻塞更新为：BO 无归属/不回收导致 arena 耗尽；插件建完设备后**从未 `Submit`**（§9.6）。 |
| 2026-12-03 夜 | **触发源解耦（P1b）**：`patches/xnu/dagu-gpu-bringup-register.patch` 在 `bsd_init.c` 登记；`NativeUfs.cpp` 零 GPU 引用（§11.1）。 |
| 2026-12-04 | **架构审计完成**：10 个模块 agent + 综合主报告，43 条差距（P0×3/P1×17/P2×19/P3×4）、行动项 skeleton 5/fill 35/verify 10（`_work/reports/gpu-audit-master.md`）。 |
| 2026-12-04 | **SK-01**：`cp/A650Cp.cpp`(666) → cp(357)+`A650Pm4.h`(61)+`ring/A650Ring.cpp`(89)+`submit/A650Submit.cpp`(213)；24 个 `A650Cp` 符号守恒；真机验证通过。 |
| 2026-12-04 | **SK-02**：`service/A650Accelerator.cpp`(1196) → `A650Publish.cpp`(576)+`A650UserClient.cpp`(519)+`diag/A650Diag.cpp`(92)+3 个头；符号守恒；真机验证通过。 |
| 2026-12-04 | **SK-03**：新增 `vm/A650Vm` 接缝，`A650Smmu` 改为经它访问页表（纯转发，行为不变）。 |
| 2026-12-04 | **订正审计结论**：`AHB_FENCE_RANGE_0=0x802800A0` **不是缺陷**（mainline 与真机读回一致，magic register，无位域表）；GAP-02 机理订正为"100 ms 被 `/1000` 放大 41667 倍 ≈ 69 分钟"（Turnip 下发的 timeout 永远 ≤100 ms）。 |
| 2026-12-04 | **SK-04**：删空壳探针 `dagu_gpu_power_probe_run`/`dagu_gpu_smmu_probe_run`、`A650BootArgs.{h,cpp}`、`DaguTrace::Note`（含接口与 mock 的 override）、`A650GmuAdapter::CleanRegion`；同步 `build-dagu-a650-gmu.py` 的 REQUIRED 符号表与 host 测试用例。 |
| 2026-12-04 | **SK-05**：六处注释与实现矛盾订正（仅注释行，`git diff` 已确认无代码行变动）；其中 `SptpracEnable` 的论证被复核确认**原本正确**（审计误判）；`GmuAdapter::CleanRegion` 已随 SK-04 删除。 |
| 2026-12-04 | **fl06 证伪 GAP-09 归因**：我们自己的 6 MiB 分配全走快路径成功，`vm_page_find_contiguous` 失败属他人；分片分配保留为健壮性改进。⇒ "从不 Submit"仍未定性，转用插件打点解码定位放弃点。 |
| 2026-12-04 | **真凶定到 GAP-09**：`floor-contract` 证明 floor 已全过（REQUIRED 66 项在 A650 全真），真正失败是 `vkCreateDevice` 的 **6 MiB 连续物理分配**（`vm_page_find_contiguous(num=1536)` 两次 found 0 pages）；插件侧 40 字符截断点定位在 `NativeAdrenoMetalPlugin.mm:743` 的 `%.40s`，完整细节补丁已备（`floor-detail-visible.patch`）。 |
| 2026-12-04 | **取证结论**：14 个工件**全部无 panic**（`state` 全 2、`write_errors` 全 0）；"`open#5` 之后系统挂了"的推测**被推翻**——多数工件 `open#5` 之后仍有上千行（p1 +3673 行）；fl04 是导出时点问题（停在 `open#4` CLOSE 后 17ms）；屏幕末行 `MACH Reboot` 判别力为零 ⇒ 未确认 |
| 2026-12-04 | **`msgbuf` 早已是 1 MiB**（`board.toml` 有 `msgbuf=1048576`，等于 `MAX_MSG_BSIZE`，`subr_log.c:609` 允许）⇒ 缓冲区本可存约 8 分钟，"只有 95 秒"是导出时机导致的，不是容量 |
| 2026-12-04 | **fl03 拿到完整窗口（25s→286s）**：首次抓到失败点 `BoAlloc -> NoMemory (0xe00002bd)` @237s（pid=235）；同时发现 `clientMemoryForType` 的 `asked=0x0`——**客户端根本不传缓存模式**，此前"我们改写缓存模式"的假设被推翻。据此实现 GAP-07（BO 归属 + 关闭回收）。 |
| 2026-12-04 | **日志节流**：`A650UserClient` 的逐调用 enter/exit 改由 `dagu-gpu-verbose` 控制（默认关），失败仍打印；因 msgbuf 仅容约 95 秒，过密日志把关键窗口挤掉了。 |
| 2026-12-04 | **fl01 真机判读**：hwcg 生效（`RBBM_CLOCK_CNTL 0x0→0x8AA8AA82`、表 49 项）、`DeviceInfo` 五字段生效（日志 `chip=0x6050002 gmem=1179648`），但客户端仍是 53 次调用全 Success 后停住、**无 `Submit`**。据此定位到 `clientMemoryForType` 强行改写缓存模式（见 §11.4 fill 第二批）。 |
| 2026-12-04 | **fill 第一批落地**：应用 `gap01-bomap-bounds`、`gap02-waitfence-time`、`irq-clear-and-hang`、`hwcg`、`devinfo` 五个草案；host PASS、BUILD=0，待真机验证。hwcg 的 host 清单需手工补（草案对 HEAD 的那一 hunk 上下文不符）。 |
| 2026-12-04 | 7 份补丁草案完成评审（`_work/patches-proposed/`）：BoMap 越界、WaitFence 超时、IRQ ack/hang、hwcg 49 项表、DeviceInfo 五字段可落地；GAP-06 否决；GIC 接线为初稿。 |

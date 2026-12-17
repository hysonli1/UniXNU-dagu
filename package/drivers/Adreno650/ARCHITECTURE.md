# package/drivers/Adreno650 — GPU 架构（living）

> **计划与进度看 [`PLAN.md`](PLAN.md)**（本文件只讲架构：分层、模块、调用链、判据）。

> **本文是架构与现状的单一事实来源**。它描述"现在是什么、到哪一步、卡在哪"，而不是
> "当初打算怎么做"。设计意图保留在阶段表与偏离清单里，两者放在一起对照。
>
> **维护约定**：改动属于架构级（入口、协议、模块边界、投递链、阻塞结论）时，**直接改对应
> 章节**并更新 §12 变更记录；不要往文末追加"补充说明"——那是本文档反复失真的原因。
>
> 最后更新：2026-12-12（**`v116` 真机验收：GAP-22 Phase 2 每进程 SMMU + 环内切表 + 方法 19/20/21 + 退休去重 + `DebugTrace v2`**：`v115` 每进程页表（vm/ASID ≥ `kFirstProcVm=16`、共享只读内核子树、`TLBIASID`-only、2 MiB block、空 L3 回收）与 `v116` 的 `CP_SMMU_TABLE_UPDATE(0x53)` 环内切表、RO `StatusPage`(21) + `SubmitManifest`(19) + `SurfaceGen`(20) + Seed-Skip、退休队列 `CacheMaint` 去重（v115b 85% CPU 根因）、`DebugTrace v2`（40 B 槽 + 新事件号段）全部真机验收；host 测试按域拆成 5 个 TU（`test_main/test_smmu/test_cp/test_bo/test_publish`），`N_before == N_after == 70` 用例零删减。
>
> 上一版 2026-12-12（**`v111` Step 1 闭环，488.7 s 零 panic**：
> `IOBufferMemoryDescriptor(kIOMemoryPageable)` 自持页、`dropViews` + 租约显式管映射生命期，根治
> `pmap_assert_free`；插件窗 8→**13 槽**、`kMaxExtents` 2048→**65536**、`kMaxBo` 1024→**2048**、
> `kTotalQueues` 64→**104**、`kL3Slots` 768→**1056**、`kMaxOpenRecords` 12→**40**；`WaitFence(timeout_ns=0)`
> 纯轮询超时降 `LOG_DEBUG`，消掉 v108 的 58.3% 日志噪声；实机 `iss=ret=4151 errs=0 hangs=0`、
> `disp_dir=3713`，零 panic / 零 `pmap_assert_free` / 零 `kMaxExtents` / 零 `all 13 slots busy` / 零
> `0xe00002d6`。**下一步插队推进 GAP-22（每进程页表）**）。
>
> 上一版 2026-12-12（**bring-up 时机改串行 `v104`**：`DaguGpuBringUpService::start()` 只做日志掩码/
> boot-arg 初始化即返回，GPU 真正启动由 `dagu_gpu_late_start()` 在 `native_legacy_display_late_probe()` 末尾
> 同步、串行执行，根除 `OSKext`/`OSMetaClass` 的 `sKextLock ↔ sStalledClassesLock` AB-BA 死锁（内核另带
> `patches/xnu/dagu-premodload-lock-order.patch`；见 §1.1 与 §12）。
>
> 再上一版 2026-12-10（**M5-1 异步 `Submit` ✅ `v58`**：`dagu-gpu-async=1` 时 `SubmitIbs` 锁内只做
> 「判空间 → 签 seq → 入环 → 写 WPTR」，入环即返，完成等待交给客户端 `kMethodWaitFence`；显示端
> 改问 `A650Cp::FenceProgress()` 的 `issued`/`retired`（`surf_target[0]` 不再填 0，进度不可信按
> 未完成等）；cache 改提交前 clean+invalidate、retire 后复刷；BO 等不到 retire 就拒放/不回收。
> 实机 `gpu_fence == count == wakes == iss == ret`（`314/427/594`）、`sleeps=76/110/115`（同 `count=314`
> 时同步 `v56b` 为 `766`）、`errs=0 hangs=0`。里程碑 A6（`fl55` 全彩桌面）与 M6 真中断（`v56b`）为基线；
> 下一步每进程页表（GAP-22）与 `GetSurfaceGen`(20)）。
> 权威参考：开源 kernel `drivers/gpu/msm/`（上电/写寄存器顺序以此为准，任何偏差要能指出行号）；
> 设备树取自 `dagu_images/…/vendor_boot.img` 内 DTB（不是 dtbo.img，dtbo 内无 GPU 节点）。

---

## 0. 现在在哪里（一页读懂）

**一句话**：`fl55` 起 GPU 全链路可用并**出全彩桌面**——GMU 冷启动 → CP 自检 → SMMU → ZAP(SCM PAS 13)
→ CP 退出安全模式 → IOKit 发布 → 13 槽多客户端 → `Submit`/`WaitFence` → 合成器 swap。
内核侧零 `ring timeout`、零 SMMU fault、零客户端崩溃。

| 环节 | 状态 | 证据/位置 |
|---|---|---|
| 窗口映射 / 电源 / SMMU / GMU 冷启动 / GX / CP / fence | ✅ 真机通过 | §3.2 |
| ZAP（`a650_zap.elf` + `CP_SET_SECURE_MODE(0)`） | ✅ **`fl55` 真机通过** | §6 |
| IOKit 发布 + user client + 隧道 + mailbox | ✅ 真机通过 | §5.2 |
| ABI v2（20 方法 + 状态页 21）与官方插件对接 | ✅ 真机通过（`v116` 起宣告方法 19/20/21） | §5.1 |
| `AGXAccelerator`（真 `IOAcceleratorES` 子类）被 Metal 发现 | ✅ `matching IOAcceleratorES -> 1` | §5.5 |
| addon 投递 + 两处挂载 + 信任包 | ✅ `stage=5 status=0 files=10` | §8 |
| `vkCreateDevice` + 设备创建期 BO 路径 | ✅ 多进程通过（含 6 MiB 大 BO） | §9 |
| **`Submit` / `WaitFence`** | ✅ **`fl44` 起真机通过（A5）**，`fl55` 零超时；**M5-1（`v58`）起可异步**：入环即返、客户端等 fence | §9.3 |
| **多客户端（13 槽窗口）** | ✅ **`v111` 真机通过**：`kMaxPluginClients=13`（slot 0 512 MiB @ `0x80000000` + slot 1..12 各 128 MiB，合计 2048 MiB 铺满 `0x80000000..0x1_00000000`）/ `kMaxBo=2048` / `kTotalQueues=104` / `kL3Slots=1056` / `kMaxOpenRecords=40`（8 槽起点是 `fl52`） | §2 |
| **用户 BO 内存模型** | ✅ **`v111` 真机通过**：用户 BO 由 `IOBufferMemoryDescriptor(kIOMemoryPageable)` 自持页，映射生命期走 `dropViews` + 租约显式管理，`pmap_assert_free` 归零 | §2、§7 |
| **`WaitFence(0)` 降噪** | ✅ **`v111`**：纯非阻塞 fence 轮询超时（`0xe00002d6`）降 `LOG_DEBUG`，v108 klog 的 58.3% 噪声消失；`timeout_ns>0` 仍完整 WARN/ERROR | §10 |
| **A6 全彩桌面** | ✅ **`fl55` 真机通过**：3 个进程并发、18 swap、0 崩溃 0 fault | `PLAN.md` §1 |
| **真中断（GPU M6）** | ✅ **`v56b` 真机通过**：GIC SPI 300 / INTID 332（`armcpu_spi_attach`），ISR 读 `0x201` + 写 `0x37` 应答 + `thread_wakeup`；fence 等待 `thread_block` 零忙等，`dagu-gpu-irq=0` 可回退轮询 | §2 中断行、`PLAN.md` §2 |
| **异步 `Submit`（M5-1）** | ✅ **`v58` 真机通过**：`dagu-gpu-async=1` 入环即返（不再等 fence）、显示端 `FenceProgress()` 取 `issued`/`retired`、cache/BO-drain 护栏；`gpu_fence == count == wakes == iss == ret`、阻塞等待约降 10× | §2 CP/Ring/Submit 行、`PLAN.md` §2 |
| **每进程 GPU 页表（GAP-22 Phase 2）** | ✅ **`v115` 真机通过**：每插件连接一张页表（`CreateVm`/`DestroyVm`，vm/ASID ≥ `kFirstProcVm=16`），进程表共享只读内核子树 L1[1]、各自拥有用户窗；切 VM 只发 `TLBIASID`；2 MiB block + 空 L3 即时回收 | §0.1、§2 |
| **`CP_SMMU_TABLE_UPDATE(0x53)` 环内切表** | ✅ **`v116` 真机通过**：`Submit` 直接把 9 词 `CP_SMMU_TABLE_UPDATE` 包排进 ring 换 CB0.TTBR0；kick 后回读硬件做探针，未生效 fail-closed 回 CPU 切表 | §0.1、§2 |
| **方法 19/20/21 API 面** | ✅ **`v116`**：`SubmitManifest`(19) + `SurfaceGen`(20) + Seed-Skip（`kParamsSubmitManifestSeed` bit4）、RO `StatusPage`(21)（`IOConnectMapMemory64('STAT')`，`kParamsStatusPage` bit5）宣告；三个 boot-arg 可单独回退 | §0.1、§5.1 |
| **退休队列 `CacheMaint` 去重 + `DebugTrace v2`** | ✅ **`v116`**：`hw_retired <= software_retired` 一次比较即跳维护；trace 槽 40 B、新事件 `RetirePass`/`StatusPagePub`/`CacheMaintSkip`/`CpTableSwitch`，`_work/tools/forensics/dagu-trace.py` 与 `dagu-cdc.py` 自检覆盖 | §0.1、§10 |
| 当前阶段 | **GAP-22 Phase 2（`v115`/`v116`）真机验收 ✅**；主线回到 M5 余项（`gmem_base`、DCVS/DDR 投票、`SetPriority` 调度）与 host 测试按域维护 | `PLAN.md` §2 |
| 待补功能 | `gmem_base`、`Status` 计数器语义、DCVS/DDR 投票（方法 19/20/21 已实现） | §11.2 |
| GPU↔UFS 解耦 | ✅ 四层全部断开（符号/链接/执行时机/**触发源**） | §11.1 |
| **架构审计** | ✅ 10 模块 + 主报告：43 条差距，行动项已基本结清 | `_work/modules/gpu/gpu-audit-master.md` |
| **bring-up 时机** | ✅ **`v104`**：`start()` 只初始化日志掩码；GPU 在显示晚期探针末尾同步串行启动（`sKextLock ↔ sStalledClassesLock` AB-BA 死锁根除） | §1.1、§12 |

**别再查**（已排除或已推翻）：`chip_id` 编码、`fd_dev_gen`、cache UUID、WSI、内核栈、`gDevice` 生命周期、
页表 L3 槽位（96→768 已解决）；`AHB_FENCE_RANGE_0` 的 `0x802800A0` **不是错的**（magic register，
`0x80A008A0` 只是 vendor 分支口径，§6）；ZAP"不可行"已被 `fl55` 推翻（SCM PAS 13 走通，无需 PIL）。

---

### 0.1 `v115`–`v116`：GAP-22 Phase 2 已验收架构（每进程地址空间）

> 这一段只写"现在是什么"。四个契约都已真机跑过，且每条都有 host 单测钉住（`tests/`）。

1. **每进程（每连接）页表**（`v115`）：`A650Smmu::CreateVm(pid, comm, &vm)` 给每个插件连接一张页表
   （`vm`/ASID 从 `kFirstProcVm = 16` 起，CB0 走进程表、CB1 保持内核/GMU 的固定身份 2/1）。所有进程表
   **共享同一棵只读内核子树 L1[1]**，各自只拥有用户窗 ⇒ 内核页只映射一次。销毁顺序是硬约束：先
   `TLBIASID`（只打本 VM）再还页表页，**永远不发 TLBIALL**（会打穿其它进程）。`A650PtPool` 预增长、
   2 MiB block 映射、"最后一张表落下即整块回收空 L3"都在 `v115` 落地。
2. **环内切表**（`v116`）：`A650Cp::BuildCpTableUpdate()` 生成 9 词 `CP_SMMU_TABLE_UPDATE(0x53, count=4)`
   包（ttbr0 lo/hi + contextidr + cb_num，头字由 `Pm4Type7` 带两段奇偶校验），由 `Submit` 直接排进 ring；
   CP 取到即换 CB0.TTBR0，**不再 drain + CPU MMIO**。`ProbeCpTableSwitchLocked()` 在 kick 之后**回读硬件**
   `CB0.TTBR0` 做实证：没换成功就 fail-closed 并回退 CPU 切表（`dagu-gpu-cp-table-switch=0` 可关）。
3. **用户态可见的进度面**（`v116`）：`Query.flags` 新增 `kParamsSubmitManifestSeed`(bit4) 与
   `kParamsStatusPage`(bit5)。方法 19（`SubmitManifest`，记录里带 24 B `cpu_tag`）配 **Seed-Skip**：
   同 tag + 同区间 = 没脏，不做 `dc civac`；方法 20（`SurfaceGen`）回本连接某 BO 的"GPU 写过几次"；
   方法 21 是 4 KiB **只读**状态页（`IOConnectMapMemory64(kStatusPageType='STAT')`，seqlock：`seq` 偶数
   才是有效快照），用户态零陷入读 `submitted`/`global_retired`/`fault_epoch`。三个特性分别由
   `dagu-gpu-manifest`、`dagu-gpu-manifest-seed`、`dagu-gpu-status-page` 控制，关掉即不宣告、行为退回
   `v115b`。
4. **退休队列去重 + `DebugTrace v2`**（`v116`）：`RetireTargetAdvanced()`/`RetireWatermarkNext()`
   （header-only，`services/A650Retire.h`）用有符号差值判"hw 水位是否真的前进"，等价于官方
   `hw_retired <= software_retired ⇒ nothing to do`，水位只前进不回拨 —— 修掉 `v115b` 里 4 个
   `WaitFence` 线程 + 退休线程对同一批 fence 反复全量刷 cache 的 85% CPU。`DebugTrace` 槽固定 40 B，
   新增 `GPU_CLIENT/RetirePass`(0x08)/`StatusPagePub`(0x09)、`GPU_BO/CacheMaintSkip`(0x16)、
   `GPU_CP/CpTableSwitch`(0x36)；解析器在 `_work/tools/forensics/dagu-trace.py`（70 用例）与
   `dagu-cdc.py`（26 + 1 skip），host 侧另钉死事件号段互不重叠。

---

## 1. 分层与真实调用链

### 1.0 目录布局（5 块，`v115` 起）

```text
package/drivers/Adreno650/
├── include/      纯接口（`Gpu*.h` 抽象 + `A650Abi.h`/`A650Layout.h`/`A650Regs.h`/`A650SmmuRegs.h` 契约）
├── services/     IOKit 外壳与用户可见协议
│   ├── A650Publish.cpp / A650UserClient.cpp    发布面 + 方法 1..21
│   ├── A650Accelerator.h / A650ServiceState.h  契约与跨 TU 共享状态
│   ├── A650Retire.h / A650StatusPage.h / A650LogPolicy.h   header-only 判据（内核与 host 共用）
│   └── bo/       A650BoArena.* + A650BoCache.*（`v111` 拆成两个编译单元，静态守卫各跑一遍）
├── kernel/       组合根 + 唯一入口 + 按 layer 分目录
│   ├── GpuDevice.cpp / GpuPlatformData.cpp        组合根（唯一启动序列）
│   ├── DaguGpuEntry.cpp / DaguGpuBringUpService.cpp   仅有的两个入口
│   ├── board/    A650Board / A650KernelIo / A650Io / A650PlatformData / A650Power / A650Hwcg
│   ├── smmu/     A650Smmu（原 `A650Vm` 接缝已并入）/ A650SmmuPageTable / A650PtPool / A650SmmuFaultDump.h
│   ├── gmu/      A650GmuAdapter + A650GmuColdStart
│   ├── cp/       A650Cp + A650Ring + A650Submit + A650Pm4.h
│   ├── irq/      A650Irq + A650IrqShared.h
│   ├── zap/      A650Zap（SCM PAS 13 + `CP_SET_SECURE_MODE(0)`）
│   └── memory/   A650Memory
├── diag/         DaguTrace（`GpuTrace` 真机实现）+ A650Diag（方法/pid 取证表）
├── tests/        host 测试：GpuMock.h + test_common.h + 按域 5 个 .cpp
│                 （test_main / test_smmu / test_cp / test_bo / test_publish）
│                 + run-host-tests.sh + gmu_startup_host_test.c（kit HFI 启动表，C ABI）
├── docs/         ioaccelerator-base-abi.json（官方 ABI 基线快照）
└── firmware/     a650_gmu.bin / a650_sqe.fw / a650_zap.{elf,b00,b01,b02,mdt}
```

> **旧布局已清空/迁移**（`v115` 目录整理）：`core/` → `kernel/`；`service/` → `services/`（含 `bo/`）；
> `power/A650Power.*` → `kernel/board/`；`smmu/` 下的 `A650Vm` 接缝合入 `kernel/smmu/A650Smmu.*`；
> `data/ioaccelerator-base-abi.json` → `docs/`。`core/`、`service/`、`data/` 三个旧顶层目录已无文件。
> 没有 `bringup/` 子目录：入口只有两个文件，直接放 `kernel/`。

### 1.1 内核侧（当前真实路径）

```
boot arg: gpu-addon=1 … dagu-gpu-start=1        (board.toml；关键项必须靠前)
        │
        ▼
bsd_init.c 在 vfsinit() 之后 weak 调用 dagu_board_init_run_bsd()，其 L3_EARLY_SERVICES 清单里的
gpu_bringup 钩子（prio 10）再调 dagu_platform_late_init()（设备层补丁 `patches/xnu/dagu-board-bsd-init.patch`，
2026-12-17 由原三条早启注册补丁合并而来，历史补丁名见 §12「路径口径」；钩子清单在
`package/core/Board/DaguBoardInit.{h,cpp}`，以后新增早启驱动只改这份清单；存储驱动里没有任何 GPU 引用）
        ▼
package/drivers/Adreno650/kernel/DaguGpuBringUpService.cpp   dagu_platform_late_init()
        │  只登记：gIOCatalogue->addDrivers({IOClass=DaguGpuBringUpService,
        │                                     IOProviderClass=IOResources})
        ▼   ⋮ IOKit 匹配（真机约 40 s）⋮
DaguGpuBringUpService::start(provider=IOResources)   只做日志掩码/boot-arg 初始化即返回（不起线程）
        ▼   native_legacy_display_late_probe() 末尾（package/drivers/Display/DaguDisplayGlue.cpp）
            → dagu_board_init_run_late_gpu()（DaguBoardInit 的 L6_LATE_GPU prio 10 钩子，弱符号）
dagu_gpu_late_start()   同步、串行、幂等（按 dagu-gpu-start=1 门控）
        │  → dagu_gpu_start_run()（DaguGpuEntry.cpp：唯一生产入口）
        │  （gDevice/GpuBoard/GpuTrace 堆分配，故意泄漏，与内核同生命周期）
        ▼
kernel/GpuDevice.cpp ──┬── GpuIo      → A650KernelIo         （kernel/board/）
                       ├── GpuPower   → A650Power            （kernel/board/）
                       ├── GpuSmmu    → A650Smmu → A650SmmuPageTable（kernel/smmu/；原 `A650Vm` 接缝已并入 `A650Smmu`）
                       ├── GpuMemory  → A650Memory           （kernel/memory/）
                       ├── Gmu        → A650GmuAdapter + A650GmuColdStart（kernel/gmu/）
                       ├── GpuCp      → A650Cp + A650Ring + A650Submit   （kernel/cp/）
                       ├── GpuIrq     → A650Irq              （kernel/irq/，**GIC SPI 300 真中断，`v56b`**）
                       └── GpuZap     → A650Zap              （kernel/zap/，PAS 13；fl55 起生产路径加载）
        ▼
services/  IOKit 外壳（发布面/客户端/BO 两个编译单元；diag/ 另有 2 个 .cpp，§10）
    ├─ A650Publish.cpp       A650AcceleratorService（发布面）+ AGXAccelerator : IOAcceleratorES
    │                        13 槽插件窗口 kMaxPluginClients=13 + MakeUserClient + 内核内自测
    ├─ A650UserClient.cpp    AGXDeviceUserClient（20 方法 ABI v2 + 状态页 21）：隧道 + mailbox + BoImport
    ├─ bo/A650BoArena.cpp    BO 分配/映射/回收（4 KiB 粒度、按连接实例归属）+ bo/A650BoCache.cpp 缓存维护
    ├─ A650StatusPage.h / A650Retire.h   header-only：状态页 seqlock / 退休水位判据（内核与 host 共用）
    └─ A650ServiceState.h    跨 TU 共享状态（gInfo/gArena/gDevice/gQueues/槽位表）；include/A650Abi.h 线协议
```

**入口只有两个文件**：`DaguGpuBringUpService.cpp`（登记 + `dagu_gpu_late_start`）与 `DaguGpuEntry.cpp`
（boot arg 解析 + 启动序列）；历史的多入口分发与 stage 枚举已全部收敛到这两处。

**为什么 bring-up 必须在显示探针末尾同步跑（`v104`，`9e240ef`）**：`OSKextLoadKextWithIdentifier()` 全程持全局
`sKextLock`，再在 `OSRuntimeInitializeCPP` 里由 `OSMetaClass::preModLoad()` 去拿 `sStalledClassesLock`
（`sKextLock → sStalledClassesLock`）；而自注册 `OSMetaClass` 的驱动（KeyStore/Backlight/Touch/SensorHid/
Display/AGXAccelerator/NativeUfs）方向相反：`preModLoad` 先持 `sStalledClassesLock`，`postModLoad` 的
`OSKext::lookupKextWithIdentifier` 再取 `sKextLock`。两边一旦并发即 AB-BA，`sKextLock` 永久卡死、全局
`IOService::doServiceMatch` 冻结、`IOMedia` 永不 matched（v103 屏拍先落在早期 `IOGPUFamily`，摘掉后无缝转移到
纯苹果原生 kext ⇒ 证明是本板通用死锁，与具体 kext 无关）。所以 `start()` 不再拉起 bring-up 线程：GPU 改由
`native_legacy_display_late_probe()` 的最后一步同步调用，那一刻所有 preModLoad/postModLoad 都已在本线程上逐个
结束，全程零并发（实测 bring-up ~84 ms，对启动路径可忽略）。内核同时带
`patches/xnu/dagu-premodload-lock-order.patch`（移植上游 `native-modload-lock-order`：load 与运行期注册统一
一个锁序，并把 `postModLoad` 的解锁改为严格逆序；另加 D1/D2 两处加固）作为第二道保险。

### 1.2 用户态三段与投递（不是我们的代码，但决定成败）

| 段 | 角色 | 关键事实 |
|---|---|---|
| 插件 `NativeAdrenoMetal.bundle` | Metal 发现的 `_MTLDevice` 子类 | 按 `MetalPluginName` 加载；**每个进程各跑一份** |
| 桥接 `NativeMetalBridge.rs` + `metal2vulkan-runtime` | 把 Metal 调用翻译成 Vulkan | **runtime floor** 决定"设备能不能用"（§9.2） |
| 后端 `libvulkan_freedreno.dylib`（Turnip） | 真正的 Vulkan 驱动 | 通过本驱动暴露的 user client 与 GPU 对话 |

调用方向：`Metal → 插件 → bridge → Turnip → (隧道) → 本驱动`。用户态靠 addon 投递
（`打包 → payload → DarwinBoot memory-map → 内核安装/挂载`，§8）迭代，**这条链已真机验证可用**。

---

## 2. 模块清单与实现状态

| 模块 | 抽象 | 实现 | 状态 | 完成判据（可观测） |
|---|---|---|---|---|
| I/O 窗口 + 电源 | `GpuIo` / `GpuPower` | `A650KernelIo` / `A650Power` | ✅ | 读回 chipid、`CX_GDSCR.bit31=1`、`SPTPRAC_PWR_CLK_STATUS` bit6/7 清 |
| SMMU（每进程页表） | `GpuSmmu` | `A650Smmu` → `A650SmmuPageTable`（`kernel/smmu/`） | ✅ **`v115`** | SMR/S2CR/CB0 读回一致、`CBn_FSR=0`；每连接 `CreateVm` 一张页表（vm/ASID ≥ `kFirstProcVm=16`），共享只读内核子树 L1[1]、各拥有用户窗；销毁 TLBIASID-only；2 MiB block + 空 L3 回收 + 池预增长 |
| 内存 | `GpuMemory` | `A650Memory` | ✅ | 写后读回一致、clean 后 GMU 可见 |
| GMU | `Gmu` | `A650GmuAdapter` + `A650GmuColdStart` | ✅ | `CM3_FW_INIT_RESULT=0x100`、`HFI_CTRL_STATUS.bit0=1` |
| 中断 | `GpuIrq` | `kernel/irq/A650Irq`（**真 GIC 中断**）+ `A650IrqShared`（ISR 令牌/计数） | ✅ **`v56b`** | GIC **SPI 300 / INTID 332**（level-high）经 `armcpu_spi_attach` 注册；attach 期间保持 masked → CP 自检后 `Start()` 清旧位再 unmask；ISR 读 `RBBM_INT_0_STATUS(0x201)` 并写 `RBBM_INT_CLEAR_CMD(0x37)` 应答（写 `0x201` 在 level-high 线上清不掉会风暴）；fence 等待 `assert_wait_timeout` + `thread_block` 零忙等；接线失败 / `dagu-gpu-irq=0` 不致命、降级轮询 |
| CP / Ring / Submit | `GpuCp` | `A650Cp` + `A650Ring` + `A650Submit` | ✅ | `rptr==wptr`、`CP_MEM_WRITE` 自检、fence 落 `memptrs+4`、`Timestamp` 递增；**M5-1（`v58`）起 `dagu-gpu-async=1` 入环即返**，`FenceProgress()` 给 `issued`/`retired`，环满不烧号 |
| **ZAP** | `GpuZap` | `kernel/zap/A650Zap.cpp`（`ZapLoadPil`） | ✅ **`fl55`** | SCM **PAS 13**：`PAS_INIT_IMAGE`/`PAS_MEM_SETUP(pa=0x8681a000,len=0x1000)`/`PAS_AUTH_AND_RESET` → `CP_SET_SECURE_MODE(0)`；`RBBM_SECVID_TRUST_CNTL(0xf400)` 读回 **1→0** |
| BO 内存 | — | `services/bo/A650BoArena` | ✅ **`v111`** | 4 KiB 粒度：`ValidateAlloc(bytes, align_log2)` 是唯一校验入口（`bytes` 非 0 且 4 KiB 对齐、`align_log2 ∈ [12,24]`），**绝不向上圆整**；归属粒度 = 连接实例 `Entry.owner_client`；**用户 BO 的页由 `IOBufferMemoryDescriptor(inTaskWithOptions(nullptr, InOut\|MapperNone\|Pageable[\|WriteCombine]))` 自持**（用户映射映它的 `vm_object`，`pmap_assert_free` 不允许 `IOFreeContiguous`/`withPhysicalAddress` 回流，host 测试有静态守卫），内核 CPU 视图走 `Backing::Contig`；`kMaxBo=2048`、`kMaxExtents=65536`（= 单 BO 上限 256 MiB / 4 KiB 的最坏页数） |
| 服务/ABI | `GpuService` | `A650AcceleratorService`（`services/A650Publish.cpp`）+ `services/A650UserClient.cpp` + `diag/A650Diag` | ✅ 21 方法面（1..20 + 状态页 21） | 插件侧 `Query/GetDeviceInfo/…` 全 `Success`；13 槽窗口按 pid/comm 分槽 |
| Metal 发现 | — | `AGXAccelerator : IOAcceleratorES` | ✅ | `matching IOAcceleratorES -> 1` |
| **`BoImport`(16)** | — | `services/A650UserClient.cpp` + `services/bo/A650BoArena.cpp` | ✅ **`fl52` 起** | `Query.flags` 宣告 `kParamsHostImport`；可写非一致导入走 `dc civac`（经 `phystokv` 取别名，仅内核 DRAM 范围）；导入句柄与自有 BO 同表管理 |
| **`SubmitManifest`(19) / `SurfaceGen`(20)** | — | `services/A650UserClient.cpp` + `services/A650Publish.cpp`（宣告） | ✅ **`v116`** | manifest 4080 B 只校验长度后取指针，24 B `cpu_tag` 驱动 **Seed-Skip**（同 tag + 同区间 = 不脏、不刷 cache）；`SurfaceGen` 回 `Arena::SurfaceGen`（未知/归属不符回 0）；`dagu-gpu-manifest`/`-manifest-seed` 关掉即不宣告 |
| **`StatusPage`(21)** | — | `services/A650StatusPage.h` + `services/A650Publish.cpp` | ✅ **`v116`** | 4 KiB **只读**共享页（`IOConnectMapMemory64(kStatusPageType='STAT')`，magic 'ADRS'/ver 1），seqlock：`seq` 奇 → RELEASE → payload → `seq` 偶 RELEASE，**偶 seq 才是有效快照**；`dagu-gpu-status-page=0` 不宣告 |
| **环内切表** | `GpuCp` | `kernel/cp/A650Cp.cpp`（`BuildCpTableUpdate` + `ProbeCpTableSwitchLocked`） | ✅ **`v116`** | 9 词 `CP_SMMU_TABLE_UPDATE(0x53, count=4)` 包由 `Submit` 排进 ring，CP 取到即换 CB0.TTBR0；kick 后回读硬件做探针，未生效 fail-closed 回 CPU 切表；`dagu-gpu-cp-table-switch=0` 回退 |
| **退休队列去重** | — | `services/A650Retire.h` | ✅ **`v116`** | `RetireTargetAdvanced()` 有符号差值判 hw 是否前进、`RetireWatermarkNext()` 水位只前进；同一 fence 第二次进来 0 维护（`v115b` 85% CPU 的 `CacheMaint` 根因） |
| 多客户端 | — | `services/A650Publish.cpp` 槽位表 + 全局 queue/BO 池 | ✅ **`fl52` 起步，`v111` 扩到 13 槽** | 13 槽插件窗口；`kMaxPluginClients=13` / `kMaxBo=2048` / `kTotalQueues=104` / `kL3Slots=1056` / `kMaxOpenRecords=40`；槽位表由 `constexpr static_assert` 守住（表项完备、2 MiB 对齐、无洞无重叠、收在 4 GiB、VA 总量装得进 `kL3Slots`）；关闭前 `waitPendingWork` |
| 每进程 GPU 页表 | — | `kernel/smmu/A650Smmu.cpp` | ✅ **`v115` 真机通过** | `CreateVm`/`DestroyVm` + ASID 分配器（≥ `kFirstProcVm=16`，不与 1/2 冲突）；进程表共享只读内核子树 L1[1]、各自拥有用户窗；切 VM 只发 TLBIASID；2 MiB block + 空 L3 即时回收 + `A650PtPool` 预增长；host 单测钉住 ASID 唯一性/回收顺序/容量与 churn |

**CP / Ring 关键状态**：`poisoned_` 锁存——首次 `RingKick` 超时即置位，此后所有 `SubmitGate` 直接拒绝
（避免在坏 CP 上继续堆提交）；`RingKick` 超时 **2000 ms**（`kPollCount=20000` × 100 µs），超时打
`RingTimeoutDiag`（IB 列表 + `cb*_fsr` + `rbbm_int`）；清中断位统一走 **`RBBM_INT_CLEAR_CMD(0x37)`**。

---

## 3. 阶段机与真实启动序列

### 3.1 阶段表（设计意图，保留作对照）

`PlatformData → MapWindows → PowerCx → Clocks → Firmware → Memory → SmmuMap → GmuColdStart →
HfiStart → GxPower → IrqEnable → CpStart → Publish`（依次对应 `adreno_of_get_power`、`ioremap`、
`gmu_enable_gdsc`、`gmu_enable_clks`、`load_firmware`、`gmu_memory_probe`、`gmu_iommu_init`、
`a6xx_gmu_fw_start`、`a6xx_gmu_hfi_start`、`oob_set(oob_gpu)`、`a6xx_gmu_irq_enable`、
`a6xx_start`+`a6xx_rb_start`、`_adreno_start` 返回）。

> 实际顺序：阶段表跑到 CP 启动 + irq poll 之后，`StartEngine()` 才调 `ZapLoadPil`（`GpuDevice.cpp:190-201`），
> 然后 `PublishAccelerator`。阶段表本身仍是设计意图，未被 `Start()` 逐项驱动。

### 3.2 真实启动序列（`fl55` 实测）

```text
GMU 冷启动(fw_init=0x100) → GX 上电 → CP 消费 ring(rptr==wptr)
  → CP_MEM_WRITE 自检(0x5AFE1234) → fence 落 memptrs+4
  → ZAP: PAS 13 三连 + CP_SET_SECURE_MODE(0) → SECVID_TRUST_CNTL 1→0
  → GIC SPI 300(INTID 332) attach(masked) → CP 自检 → unmask → ISR(0x201→0x37) thread_wakeup
  → IOKit 发布 → AGXDeviceUserClient（13 槽，按 pid 领槽）
  → BO arena(BoAlloc/BoMap/BoCpuMap) → Submit(CP_INDIRECT_BUFFER；M5-1 起异步，入环即返) → WaitFence
  → DAGU-SWAP validate=N accepted=1 1600×2560 → 合成器取帧（M5-1 起显示端先查 FenceProgress(retired≥issued)）
```

判定依据都在日志里：`zap load: result=Ok`、`RBBM_SECVID_TRUST_CNTL=0x0 (was 0x1)`、
`RingKick consumed (rptr=… polls=…)`、`WaitFence fence N seen after 1 polls`、
`DAGU-SWAP: validate=… accepted=1`。

### 3.3 与设计的偏离（按此收敛，不在未讨论时改动架构）

1. **阶段机不是唯一主链路**：`GpuDevice::StartGmu()` 自己排序列，阶段机只被 `Start()` 使用。
   → 建议把 `StartGmu` 序列搬进阶段表，删掉并行实现。
2. **入口已收敛**：设计是 1 个入口 + stage 参数；现在是 2 个文件、按 boot arg 分发，stage 枚举已删除。
3. **GX/OOB 语义双份**：`Gmu::OobSet`（恒 Unsupported）与 kit `A650GmuPowerGx`（内含 OOB）→ 择一。
4. ~~**ZAP 不可行**~~：旧结论（需 `subsystem_get` + PIL）已被 `fl55` 推翻，SCM PAS 13 直接可用（§6）。

---

## 4. 入口与 boot arg

| boot arg | 语义 | 备注 |
|---|---|---|
| `gpu-addon=1` | 让内核安装/挂载 addon（§8） | **必须在 `kernel_args` 最前面**（1000 字节上限） |
| `dagu-gpu-start=1` | 跑完整 GPU 启动链（唯一生产入口） | `board.toml` |
| `dagu-gpu-async=1` | 异步提交：`SubmitIbs` 入环即返，fence 由客户端 `WaitFence` 等 | 缺省/`0` = 同步；切回是唯一回退手段 |
| `dagu-gpu-probe=<level>` / `dagu-gpu-diag=<mask>` | 只读寄存器清单 / `GpuTrace` 输出掩码 | 诊断用 |
| `dagu-gpu-bp=<tag>` | 按节点名打断点/注入（阶段枚举已删除） | 仅诊断，产品路径不带 |
| `dagu-gpu-verbose=1` | 打开逐调用 `enter/exit` 日志（默认关） | msgbuf 只容约 2–8 分钟，过密反而丢窗口 |
| `dagu-watch=1` | 每 5 s 心跳 `[dagu] beat t=… store: rd/wr/err` | 区分"安静"与"挂死" |
| `tu-debug=<opts>` | 覆盖 Turnip 选项（读 `/private/var/ngpu/tu_debug` 或此 arg） | 用户态，非内核 |

**教训**：boot arg 合并后总长有 **1000 字节上限**，超出会被截断成碎片并**静默失效**；
关键开关必须放最前面，写完后要看 `payload.json` 里 `kernel_args` 的**完整 token 边界**。

---

## 5. 关键协议

### 5.1 ABI v2（20 方法 + 状态页 21，`include/A650Abi.h`）

权威来源：`UniXNU/drivers/Adreno740/NativeAdrenoABI.h`（**不是**参考项目那份 16 方法的老 ABI）。

| 项 | 值 |
|---|---|
| 版本 | `kVersion = 2` |
| 方法数 | **20**（`Submit`、`BoAlloc/Map/Free/Import`、`Metadata`、`Queue`、`Timestamp`、`SubmitManifest`(19)、`GetSurfaceGen`(20)…）+ 方法 **21** 只读状态页（`IOConnectMapMemory64(kStatusPageType)`） |
| `Submit` | **3104 B** = 32 + 24×128（`kMaxBuffers = 128`） |
| `DeviceInfo` | **64 B / 12 字段** |
| `BoMap` / `Metadata` / `SubmitManifest` | 32 B / 80 B / 4080 B |
| 打开类型 | `kPluginOpenType = 0x4147`（'AG'） |
| `Query.flags` | 已宣告 `kParamsHostImport`(1) + `kParamsOwnedCoherent`(2) + `kParamsMemoryPressure`(4) + `kParamsSubmitManifest`(8) + `kParamsSubmitManifestSeed`(16) + `kParamsStatusPage`(32)（后三项 `v116` 起，可分别用 boot-arg 关闭） |
| 校验 | 28 条 `static_assert` 钉死布局；长度检查用 **`!=`**，不接受"够大就行" |

**两条硬规则**（都踩过）：
1. **大记录不上栈**：`Submit`(3104 B)/`SubmitManifest`(4080 B) 只做长度校验后取指针，
   拷贝到 16 KiB 内核栈会 `panic: Invalid kernel stack pointer`。
2. **`extern "C"` 声明必须在文件作用域**，写在函数体内会 `expected unqualified-id`。

### 5.2 隧道协议与 mailbox

每次调用在 `structureInput` 前加 **8 字节头 `{0x4e544e4c 'NTNL', 方法号}`**，真实记录跟随其后。
客户端启动时用 `{魔法, 0xffffffff}` 扫描 selector（`0..255`），**第一个返回 0 的 selector**
被长期当作隧道入口（`NativeAdrenoUserTest.h:75-84,95-108`）。**踩坑**：任何"无条件返回成功"
的方法都会被探测选成隧道 → 方案：真实实现 + 严格长度校验。

`clientMemoryForType(0xC0DE)` 返回一页，首 dword 为 `0x4d41494c 'MAIL'`，供
`IOConnectMapMemory64(0xC0DE)` 使用；描述符要**缓存**（unmap 时本函数会被再次调用，必须给同一份）。

### 5.3 SetMetadata 文本回传

官方插件用 `SetMetadata`（handle 用伪值）把诊断文本写进驱动。
**实现要点：先记录文本，再校验 handle** —— 否则唯一的错误原因会被我们自己丢掉。

### 5.4 进度打点通道

插件用 `IOServiceOpen` 的 **type 高位**打点（`0x41470000 | value`），4 位十六进制即一条进度流
（`6800` 进入、`6801` 找到 Turnip、`6802` 建出设备、`68f2` 无设备、`7fff` 文本流起始 + `0x70cc`
每字符且**上限 63 字符**）。**打点会创建 user client（`calls=0`）**，与真实连接（`calls>0`）可分。

### 5.5 Metal 发现契约与沙箱

- 契约：`IOServiceMatching("IOAcceleratorES")` → 读 `MetalPluginName`/`MetalPluginClassName` → 加载
  `/System/Library/Extensions/<name>.bundle` → `principalClass` 必须是 `_MTLDevice` 子类。我方
  `AGXAccelerator : IOAcceleratorES`（真继承，父元类符号 `.set` 钉到审计地址），属性与 `Info.plist` 一致。
- **时序陷阱**：`kIOServiceMatchedState` 在 `start()` 返回后才置位，`start()` 内自检必然为 0；要用
  `addMatchingNotification` 验证。
- **沙箱**：三道关卡都在 `newUserClient` 之外，驱动无法自救；arch 层补丁用服务属性
  `NativeSandboxGrantProcess`（`backboardd`、`iconservicesagent`、`Preferences`、`MobileSlideShow`、
  `SpringBoard`、`CollectionsPoster`、`PosterBoard`）替代裁决。**不在名单内被拒是预期行为**。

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
| `a650_zap.elf` | 13964 B / 3 phdr / 1 reloc / span `0x1000`；**PAS 13**，`PAS_MEM_SETUP` 落 `0x8681a000`（1 页） |
| CP 上电默认**处于安全模式** | `RBBM_SECVID_TRUST_CNTL(0xf400)` 启动读回 `0x1`；不退出时 CP 一执行 IB 就 `CP_OPCODE_ERROR`/超时 |
| `AHB_FENCE_RANGE_0` | **`0x802800A0`**（magic register，无位域表；`0x80A008A0` 是 vendor 分支口径） |

**GMU 冷启动寄存器顺序**（对照 `a6xx_gmu_fw_start`，`adreno_a6xx_gmu.c:1048`）：
`GENERAL_7=1`（CM3 retention）→ RSC/PDC ucode → ITCM/DTCM 块写 → `CM3_FW_INIT_RESULT=0`
→ `CM3_BOOT_CONFIG=2` → `HFI_QTBL_ADDR/INFO` → `AHB_FENCE_RANGE_0=0x802800A0` → `CM3_CFG=0x4052`
→ `HFI_SFR_ADDR=chipid` → `PWR_COL_CP_MSG` → power_config → `CM3_SYSRESET=0` → poll `FW_INIT_RESULT==0x100`
→ GX vote/OOB → `sptprac=0x00778000` → `HFI_CTRL_INIT=1` → poll `HFI_CTRL_STATUS.bit0`。

**ZAP 序列**（XNU 无 `subsystem_get`/PIL，改走 SCM）：读 `SECVID_TRUST_CNTL`(=1) → 解析 ELF →
`PAS_INIT_IMAGE(13)` → `PAS_MEM_SETUP(13, pa, len)` → `PAS_AUTH_AND_RESET(13)` →
`CP_SET_SECURE_MODE(0)` → 复读 `SECVID_TRUST_CNTL`(=0)。**ZAP 是提交路径的硬前置**，不是可选项。

---

## 7. 所有权与生命周期

- `GpuDevice` 独占所有 layer（`Stop()`/析构释放），Board 只负责 `Make*`；阶段机按 `reached_` 位图逆序
  回滚，只回滚真正到达过的阶段；
- **要发布给"之后才调用"一方的对象必须在堆/静态存储**：`dagu_gpu_start_run()` 里的
  `trace`/`board`/`device` 全部堆分配并**故意泄漏**（与内核同生命周期）。
  曾用栈对象导致 117 秒后 `gDevice` 悬空 → `panic: Kernel data abort, far=0x1`。
- 被引用持有的依赖要一起持久化（`GpuDevice` 持有 `GpuBoard&`/`GpuTrace&`）；
- 固件 blob 由构建期从 `package/drivers/Adreno650/firmware/` 生成，运行期只读。
- **用户 BO 的页归 `IOBufferMemoryDescriptor`，不归内核 kalloc**（`v111`）：用户映射映的是该 descriptor
  的 `vm_object`，所以页不可能在映射之下被回收。销毁次序是硬约束：`waitPendingWork()`（GPU 停用）→
  `dropViews()`（拆本连接全部用户 CPU 映射）→ `ReleaseAllFor()`（清租约 + 释放 descriptor）；次序颠倒
  就是 `pmap_assert_free`。`clientDied → clientClose → free` 是一条连着的销毁链，`quiesce_`/`exitLogged_`
  保证「等 GPU 静默」与「EXIT 取证」各只发生一次。

---

## 8. 用户态投递与信任

### 8.1 打包与载荷

| 环节 | 实现 | 依据 |
|---|---|---|
| 打包 | `make-gpu-addon.py` → `NGPUADD2`（约 8.9 MB，含 bundle/`bin/`/`daemons/`） | 上游脚本 |
| payload 携带 | `kernel.macho.gpuaddon`（`build-boot.sh` 的 `GPU_ADDON=` → `--gpu-addon`） | `payload.py:214` |
| ADT 占位 | `/chosen/memory-map/GpuAddon`（16 B phys+size），缺失则 `EFI_COMPROMISED_DATA` | `devicetree.py:375` |
| loader | 读 `<kernel>.gpuaddon` 并写 memory-map | `DarwinBoot.c:346,922-940` |

### 8.2 内核安装与挂载（实测可用）

`native_gpu_addon_install()` 把 addon 内**全部条目**写到 `/private/var/ngpu/<name>`，随后
`native_gpu_addon_prepare()` 挂到 `/System/Library/Extensions` 与 `/System/Library/LaunchDaemons`。
真机读数（`initWithTask` 里打印，晚于挂载才准）：
`extensions stage=5 status=0, daemons stage=5 status=0, files=10 …`。
> **读数时机铁律**：publish 在 ~38 s、addon 挂载在 owner Data 卷就绪后 ~75 s；在 publish 时读只能拿到初始值。

### 8.3 信任包

`scripts/dagu/build-dagu-owner-trust.py` 在 Apple 模块（逐字节不变）**之前**插入 owner 模块，含 4 个
CDHash（插件、Turnip、官方 daemon、自建探针），由 `build-boot.sh --owner-trust-cache` 传入；
header = `4 + 4*count`，条目 24 B，哈希须升序。
**"信任包里有 CDHash" 只解决"能不能执行"，不解决"能不能调用"**——后者看 entitlements。

### 8.4 daemon 启动的三条真相

1. **launchd 只加载它已知的 label**：自造 label 不会被加载；官方 addon 的办法是**劫持系统已知标签**
   （`com.apple.bluetoothd`、`com.apple.iomfb_fdr_loader`），把 `ProgramArguments` 指向自己的程序。
2. **entitlements 不可缺**：`com.apple.security.iokit-user-client-class = [AGXDeviceUserClient]` 缺失时
   `IOServiceOpen` 直接被拒；`ad-hoc` 签名也必须带。
3. **输出默认被丢弃**：plist 的 `StandardErrorPath=/dev/null`，诊断期改 `/dev/console`。

### 8.5 投递相关的铁律

- **`gpu-addon=1` 必须在 `kernel_args` 最前面**（1000 字节上限，超出静默截断）；`kernel_args` 在
  `payload.json` 里是**字符串**，不是列表；
- 官方 addon 里那两份"系统 plist 覆盖"是**运行自己程序的唯一途径**（不是环境变量注入）；
- 插件身份必须与内核属性一致：`MetalPluginName`/`MetalPluginClassName` = `Info.plist` 的 `NSPrincipalClass`。

---

## 9. 用户态地层（历史与判据，已解决）

### 9.1 现象与判据链（为什么能定性）

插件连上后每个缓存目录各尝试一次：`OPEN type=0x4147 → Query → GetDeviceInfo → SetPriority →
GetTimestamp ×2 → clientClose`（`calls=11`，只有 5 个方法），最终报 `no bundled Vulkan device meets the
runtime contract: …`，`vkCreateDevice` 不出现。两次 `GetTimestamp` 在 `tu_knl_darwin_load()` 的
`if (result == VK_SUCCESS)` 分支内（`tu_knl_darwin.cc:2662-2670`）⇒ 枚举成功；桥接层在枚举后、
`Device::new` 之前还有 `physical.check()`（`NativeMetalBridge.rs:153`）⇒ 拒绝发生在设备创建前。
**措辞要准确**：`type=0x4147` 实际开了两次、两次都只有枚举方法集 ⇒ 结论是"没有一次连接走出枚举
方法集"，**不能**说成"没有第二次 open"。

> **证据污染提醒**：插件二进制里**没有** `VK_ERROR_INITIALIZATION_FAILED` 字面量（ash 的枚举名不带
> `VK_` 前缀）；打点流解出的"字符串"必须先用 `strings` 反查。

### 9.2 根因与方案（已解决：V0-b）

| 环节 | 代码 |
|---|---|
| floor **无条件要求** `storageBuffer8BitAccess` | `metal2vulkan-runtime/src/floor.rs:536`（`REQUIRED` 缺一项即 `BelowFloor`） |
| Turnip 直接取设备表 | `tu_device.cc:505`；该位**只有 a7xx 为真**（`freedreno_devices.py:771`） |
| ABI 无开关可覆盖 | flags 只有 HostImport/OwnedCoherent/MemoryPressure/SubmitManifest/StatusPage |

⇒ A650 在 pinned 的 metal2vulkan runtime 上**必然**被 floor 拒绝，与我们的驱动无关。
**实际采用 V0-b**：设备仓自建桥接/插件变体（`scripts/dagu/userland/dagu-gpu-metal-bridge-variant.py`、
`scripts/dagu/userland/dagu-gpu-metal-plugin-variant.py` + `patches/dagu-gpu-metal2vulkan-floor-a6xx.patch`），把该位从
`REQUIRED` 移到 `OPTIONAL`（连带删 `tests/floor.rs:586-589`）。**floor 会被校验两次**（桥接预检 +
`Device::new` 的 `device.rs:581`），只改前者会把失败串从 `runtime floor:` 变成 `device creation:`。

### 9.3 已解决清单（保留判据，供回归对照）

| 问题 | 现象 | 解决 |
|---|---|---|
| runtime floor 拒绝 | `no bundled Vulkan device meets the runtime contract` | 设备仓自建桥接变体（V0-b） |
| 6 MiB BO 映射失败 | `map refused by smmu (r=6)`；`GetL3 slots exhausted` | `kL3Slots` 16→96→**768**，池大小由槽位推导 |
| `Submit` 读到旧数据 | `CP_OPCODE_ERROR` 于第 672 dword | `OwnedCoherent` 下自有 BO 提升为 `wb=1,share=3`（`leaf=0xF47` WB-IS） |
| BO 归属按 pid 误杀 | 短连接关闭退掉长连接 BO → `SIGABRT` | 归属改**连接实例**（`owner_client`） |
| `uptime≈80 s` 假死机 | `TransferPoll.h` 抢占 TOCTOU | 重新查 `doorbell/OCS` + 5 s 超时（fl48） |
| 单客户端硬拒 | `A650Publish.cpp` 只放行一个槽 | 8 槽窗口（fl52） |
| CP 安全模式 | 首个 IB 必 `CP_OPCODE_ERROR` | ZAP + `CP_SET_SECURE_MODE(0)`（fl55） |
| `pmap_assert_free`（v109，291 s panic） | 用户 PTE 指着内核 kalloc 页；Jetsam SIGKILL 后 Corpse 的 `taskDied` 跳过 unmap，释放即断言 | 用户 BO 迁 `IOBufferMemoryDescriptor(kIOMemoryPageable)` 自持页 + `dropViews`/租约（`v111`） |
| `kMaxExtents` 段表误拒 | `bo spans: 4000 pages fragment into more than kMaxExtents=2048 runs` ⇒ backboardd 全屏帧缓冲失败、灰屏 | 上限抬到单 BO 最坏页数 **65536**（`v111`），段表按实际合并段数分配（v110/v111） |
| `WaitFence(0)` 日志噪声 | v108 klog 7,306 行里 4,256 行（58.3%）是同一件非事件 | `services/A650LogPolicy.h` 只把「纯非阻塞轮询 + 超时」降 `LOG_DEBUG`（`v111`） |

---

## 10. 排障手册（日志关键字 → 含义 → 判读）

`diag/` 有两种工具：`DaguTrace`（`GpuTrace` 真机实现，按 `dagu-gpu-diag` 掩码打阶段日志；产品构建用
`NullTrace`）与 `A650Diag`（方法名/返回码/方法集 + 按 pid 的取证表）。离线解析在
`_work/tools/forensics/`：`dagu-trace.py`（`DebugTrace v2` 的 40 B 环形槽解析，`--self-test` 70 用例）与
`dagu-cdc.py`（USB CDC 串口流解析，`--self-test` 26 + 1 skip）；两个 `--self-test` 都必须零失败。断点/注入只在 `dagu-gpu-bp=<tag>`
命中的节点发生，不进 `Power/Smmu/Memory/Gmu`。

| 关键字 | 含义 | 判读 |
|---|---|---|
| `published: NativeAdrenoGpu` | 服务发布（约 38 s） | 只看有没有，不看早晚 |
| `matching IOAcceleratorES -> N` | Metal 发现契约 | 必须是 `1`，`first=AGXAccelerator` |
| `zap load: result=Ok` / `SECVID_TRUST_CNTL=0x0 (was 0x1)` | ZAP 成功退出安全模式 | 缺失 ⇒ 提交必失败 |
| `ATTEMPT#N pid=…` | user client **创建尝试**（含被拒的） | 与 `OPEN` 数量差 = 创建失败次数 |
| `OPEN pid=… type=… slot=N` | 连接建立并领到槽位 | `type=0x4147` 是真实连接；`0x4147xxxx` 是打点 |
| `CLOSE how=… life=… calls=… methods=[…]` | 连接关闭与方法集 | `calls=0` 是打点；含 `Submit/BoImport` 说明走远 |
| `SubmitCore() Submit pid=… slot=… count=… ibs=… fence=…` | 真实提交 | 之后应出现 `RingKick consumed` |
| `RingKick consumed (rptr=… polls=…)` | CP 已消费 | `polls` 越小越好（1–2 正常） |
| `RingTimeoutDiag() ring timeout` | CP 超时 | 已 `poisoned_`，后续提交被拒；查 IB 内容/CP 状态 |
| `submit rejected: CP poisoned` | 锁存生效 | 这是**保护**，不是新 bug |
| `DAGU-SWAP: validate=… accepted=1` | 合成器取帧 | `accepted=1` 且尺寸 1600×2560 才算出帧 |
| `gpu addon: extensions stage=… status=…` | addon 安装/挂载 | `stage=5 status=0` 为成功（**必须在挂载后读**） |
| `deny(1) iokit-open-user-client` | user client 级沙箱拒绝 | 进程不在白名单（`mediaserverd` 属预期） |
| `panic: Invalid kernel stack pointer` | 内核栈溢出 | 检查大记录被拷到栈上 |
| `panic: Kernel data abort … far=0x1` | 空/悬空指针 | 检查发布给异步方的对象是否堆分配 |
| `spi 332 attached: readback=… router=… (masked until Start)` | GIC SPI 300 接线成功、暂不投递 | 无此行 ⇒ 已降级轮询（`dagu-gpu-irq=0` / GIC 未就绪 / SPI 槽满） |
| `spi 332 unmasked (drained=… isr=…)` | 中断开始投递 | `drained=0x0` 最干净；`isr` 是清旧位前累计的 ISR 次数 |
| `submit mode: async=1 (dagu-gpu-async, 0=synchronous)` | 异步提交开关生效（`A650Cp::Init`） | 缺省 `0`；`async=1` 时 `SubmitIbs` 入环即返（M5-1） |
| `submit mode: async=1 …` / `cp: CP_SMMU_TABLE_UPDATE probe …`（`v116`） | 环内切表生效或回退 | `probe ok` ⇒ CP 真的换了 CB0.TTBR0；`probe FAILED … fallback to CPU switch` ⇒ 已 fail-closed 回 CPU 切表（`dagu-gpu-cp-table-switch=0` 可直接回退），此时提交仍安全但每次切 VM 多一次 drain |
| `status page: …` / `v116: manifest=1 seed=1 status_page=1`（启动行） | 方法 19/20/21 是否宣告 | 三个 `1` 表示 Turnip 能看到整条 v116 面；`status_page=0` ⇒ 用户态退回 `WaitFence` 问进度 |
| `cache maint: skip … (hw_retired <= sw_retired)`（`LOG_DEBUG`） | 退休队列去重 | 正常高频出现（`v115b` 85% CPU 就是没有这一跳）；不再出现说明水位判据被改回全量刷 |
| `GPU-IRQ: attached=1 masked=0 count=… wakes=… sleeps=… errs=0 hangs=0 seen=… async=1 iss=… ret=…` | `stats` 末尾的 ISR + 异步记账行（纯只读，不动 GPU） | `count == wakes == gpu_fence == iss` 且 `ret` 追平 ⇒ 真中断 + 异步 1:1:1；`sleeps` 增速 ≈ 需要结果的等待次数（同 `count=314` 时同步 `v56b` 为 `766`）；`errs`/`hangs` 非 0 按 `seen` 位查 |
| `pmap_assert_free: Found at least one mapping to 0x… (User CPU mapping)` | 释放页时用户 PTE 还指着它 | v111 已根治；再出现说明用户 BO 的页不再由 `IOBufferMemoryDescriptor` 自持（`run-host-tests.sh` 的静态守卫会先在 host 拦下 `IOFreeContiguous`/`IOMallocContiguous`/`withPhysicalAddress`） |
| `dropViews pid=… removed N user mapping(s) over M BO descriptor(s)` | 连接销毁时拆用户 CPU 映射 | 顺序是硬约束 `waitPendingWork → dropViews → ReleaseAllFor`；N 应覆盖本连接 `BoCpuMap` 的次数 |
| `WalkPages() bo spans: … fragment into more than kMaxExtents=… runs` | 单个 BO 的物理段数超过段表上限 | v111 上限 = 单 BO 最坏页数 65536；再出现先查 BO 是否超 256 MiB，或段表被改小 |
| `refusing plugin client (pid=… comm=…): all 13 slots busy` / `alloc refused: all N slots are in use` | 插件窗或 BO 槽位耗尽 | 13 槽覆盖真机 pid 峰值；先看 `PluginSlotNoteVaPeak` 快照区分「真并发爆槽」与「槽位泄漏」 |
| `exit … -> 0xe00002d6 (poll)`（`LOG_DEBUG`） | 纯非阻塞 fence 轮询返回超时 | `WaitFence(timeout_ns=0)` 的正常语义（`vkWaitForFences(0)`），默认级别不打印；同方法 `timeout_ns>0` 仍打 WARN/ERROR——**那才是 GPU 挂死的信号** |
---

## 11. 技术债与待办

### 11.1 GPU ↔ UFS 解耦（已完成，四层全断）

**符号**：`NativeUfs.cpp` 只 weak_import 中性钩子 `dagu_platform_late_init()`，无任何 `dagu_gpu_*`。
**链接**：归档脚本加 `--no-carrier`，GPU 经框架既有 `XNU_EXTRA_LD_ARCHIVES` 以 `-Wl,-force_load`
独立链接（`libDaguA650Gmu.a` + `libDaguAccelerator.a`），未改框架仓。
**执行时机**：`DaguGpuBringUpService::start()`（IOKit）只初始化日志掩码即返回，bring-up 由
`dagu_gpu_late_start()` 在 `native_legacy_display_late_probe()` 末尾同步执行（`v104`，§1.1），现经
`DaguBoardInit` 的 `L6_LATE_GPU`（prio 10 `gpu_late_start`）钩子派发；中性钩子只做 `gIOCatalogue->addDrivers`。
**触发源**：`patches/xnu/dagu-board-bsd-init.patch` 让 `bsd_init.c` 在 `vfsinit()` 之后 weak 调用
`dagu_board_init_run_bsd()`，其中 `L3_EARLY_SERVICES` 的 `gpu_bringup` 钩子（`package/core/Board/DaguBoardInit.cpp`，
prio 10）再调 `dagu_platform_late_init()`。该补丁已把原三条早启注册补丁收口成「一个板级钩子 + 一份
`DaguBoardInit` 清单（L0..L6）」：`bsd_init` 这段只跑到 `L3_EARLY_SERVICES`，L4 外设与 L6 晚期 GPU 由各自
时机派发（`dagu_board_init_run_peripherals` / `dagu_board_init_run_late_gpu`）；早期服务以后只在
`DaguBoardInit` 清单里加行，不再动 XNU。

验收：`ar t libShengUfs.a | grep -c "A650|DaguGpu|AGX|PlatformLate"` → `0`；`kernel.macho` 里
`dagu_platform_late_init`/`dagu_gpu_start_run`/`A650BoArena…` 均存在（force_load 生效）。

### 11.2 内核侧缺口（M5 主线）

- [x] **异步 `Submit`（GAP-03，M5-1 `v58` ✅）**：`dagu-gpu-async=1` 入环即返、完成等待交客户端 `WaitFence`；环满不烧号、显示 fence / cache / BO-drain 三道护栏；`dagu-gpu-async=0` 回退同步；
- [x] **真中断（`v56b` ✅）**：GIC **SPI 300**（INTID 332）已接（`armcpu_spi_attach`），ISR 清位走 `RBBM_INT_CLEAR_CMD(0x37)`，fence 等待零忙等（`thread_block`）；
- [x] **每进程 GPU 页表（GAP-22 Phase 2，`v115` ✅）**：每连接一张页表（`CreateVm`/`DestroyVm`、ASID ≥ 16）、共享只读内核子树、TLBIASID-only、2 MiB block、空 L3 回收；环内切表见下一项；
- [ ] `gmem_base = 0`（Turnip 会消费该字段）——数值来源未确认；
- [ ] SMMU `Unmap` 与 TLBIALL 的并发安全复核；
- [ ] DCVS / DDR 投票；`SetPriority` 仍只记账，未参与调度；
- [x] **`CP_SMMU_TABLE_UPDATE(0x53)` 环内切表（`v116` ✅）**：9 词包由 `Submit` 排进 ring，kick 后回读硬件探针，失败 fail-closed 回 CPU 切表；
- [x] **方法 19/20/21（`v116` ✅）**：`SubmitManifest` + `SurfaceGen` + Seed-Skip + RO `StatusPage`，均已在 `Query.flags` 宣告且可 boot-arg 回退；
- [x] **退休队列 `CacheMaint` 去重（`v116` ✅）**：`RetireTargetAdvanced`/`RetireWatermarkNext` 水位判据（v115b 85% CPU 根因）；

已结清（不要再列）：owner 校验（F2）、Arena/页表锁（F3/C2）、`BoImport`、`SubmitManifest`、
`Status` 计数器、用户 BO 内存模型（`v111`）、`WaitFence(0)` 降噪（`v111`）、7 份补丁草案（已落地或否决）、异步 `Submit`（M5-1 `v58`）。

### 11.3 用户态 / 构建

- [ ] `glslc`/`spirv-val` 仍是本地 shim（跳过 `-O` 与结构校验）；
- [ ] Turnip 选项：参考项目设 `NativeTurnipDebug`/`NativeMetalWithhold`，我们未设（当前插件不读）；
- [x] ~~`GpuProbe` 探针 daemon~~ —— 已移除（靠劫持系统 daemon 启动，不适合产品 addon）。

### 11.4 修复与重构历史（压缩，细节在 git 与 `PLAN.md` §7）

- **SK-01..SK-05**：`cp` 曾拆为 `cp/ring/submit`，2026-12-06 目录整理时 ring/submit 并回 `kernel/cp/`（`vm` 并回 `kernel/smmu/`、原来多一层的 a650 子目录被拍平）、`A650Accelerator.cpp`(1196 行)→Publish+UserClient+Diag、
  旧 `smmu/A650Vm` 接缝（已并入 `kernel/smmu/A650Smmu.*`）、删空壳死代码、注释订正（原 `_work/modules/gpu/sk-verify.md` 已结案清理）。
- **fill 一/二批**：`GAP-01/02/04/07/09/10/13a/17`（BoMap 越界、WaitFence 换算、hwcg、归属回收、
  分片分配、SMMU WB-IS、清位 `0x37`、DeviceInfo）、`F1` UAF、`E1` 错误码契约、`C6'` 重叠永远拒绝、
  `G1` 4 KiB 粒度、`G2` 连接实例归属、CP `HwInit` 13 段。
- **提交路径硬化 + A6 前置**：`memptrs.fence` 单调、`CP_RB_WPTR` GMU 重试、`poisoned_` 锁存、
  `RingTimeoutDiag`、`kHangDetectCycles=0x1fffff`、`AppleKeyStoreState`、8 槽多客户端、ZAP(PAS 13)。

---

## 12. 变更记录

> 路径口径：2026-12-17 整仓目录重整后，模块包在 `package/drivers/<Mod>/`、公共底座在
> `package/core/{Common,Board,SysHook}`、SoC 层在 `package/soc/Qcom/`、脚本在 `scripts/dagu/`（含
> `macho_gate.py`）与 `scripts/dagu/userland/`（用户态与 GPU 变体脚本）。下表早期条目若仍出现重整前的
> 旧分层写法（含 `service/`、`core/` 等模块内旧目录名），属历史记录，按 §1.0 与本节对照阅读。
> 早启补丁：原 `dagu-ufs-storage-runtime` / `dagu-gpu-bringup-register` / `dagu-video-register` 三条于
> 2026-12-17 合并为 `patches/xnu/dagu-board-bsd-init.patch`，旧补丁名仅供追溯。

| 日期 | 变更 |
|---|---|
| 2026-12-12 | **`v116` 真机验收（`c05711b` + `02cfe50`）**：① `services/A650StatusPage.h` 新增 4 KiB RO 状态页写入器（方法 21 / `IOConnectMapMemory64('STAT')`，seqlock 偶 seq 快照），`services/A650Publish.cpp` 分配并宣告 `kParamsStatusPage`；② `services/A650Retire.h` 抽出退休水位判据（`RetireTargetAdvanced`/`RetireWatermarkNext`），退休线程对同一 fence 不再重复刷 cache（`v115b` 85% CPU 根因）；③ `A650UserClient.cpp` 实现方法 19/20（manifest 带 24 B `cpu_tag` → Seed-Skip；`SurfaceGen` 回 BO 代际），`Query.flags` 宣告 bit3/bit4/bit5；④ `kernel/cp/A650Cp.cpp` 新增 `CP_SMMU_TABLE_UPDATE(0x53)` 环内切表 + 硬件回读探针（失败 fail-closed 回 CPU 切表）；⑤ `DebugTrace v2` 槽 40 B + 新事件号段，`_work/tools/forensics/dagu-trace.py` 70 用例、`dagu-cdc.py` 26+1 skip 自检；⑥ host 测试按域拆成 5 个 TU（`test_common.h` + `test_main/test_smmu/test_cp/test_bo/test_publish.cpp`），`N_before == N_after == 70`，`-Wall -Wextra -Werror` 零警告 |
| 2026-12-12 | **`v115` GAP-22 Phase 2 每进程页表（`c2aceb6`）**：`A650Smmu` 增 `CreateVm`/`DestroyVm`/`VmTtbr0`/`NoteActiveVm`，每插件连接一张页表（vm/ASID ≥ `kFirstProcVm=16`），进程表共享只读内核子树 L1[1]、各拥有用户窗；切 VM 只发 `TLBIASID`（永不 TLBIALL）；`A650SmmuPageTable` 增 2 MiB block、空 L3 回收、`A650PtPool` 预增长；同期目录整理为 5 块（`include/` `services/`（`bo/`）`kernel/`（`board/ smmu/ gmu/ cp/ irq/ zap/ memory/`）`diag/` `tests/`，入口两文件直放 `kernel/`，`power/`→`kernel/board/`、`A650Vm` 接缝→`kernel/smmu/A650Smmu.*`、`data/`→`docs/`） |
| 2026-12-12 | **Step 1 闭环 / `v111`（提交 `2b78a7a`，13 文件 / +1698 −524；docs 同步 `docs(a650)`）**：① 用户 BO 迁 `IOBufferMemoryDescriptor(kIOMemoryPageable)` 自持页（`Backing::System`），`AGXDeviceUserClient::dropViews()` 拆本连接全部用户 CPU 映射，销毁次序钉成 `waitPendingWork → dropViews → ReleaseAllFor`，映射生命期改显式租约计数（不再猜 `getRetainCount()>1`），`IOFreeContiguous`/`IOMallocContiguous`/`withPhysicalAddress` 由 host 测试静态守卫禁止回流 ⇒ v109 的 291 s `pmap_assert_free` 根治；② 插件窗 8→**13 槽**（`512+12×128 = 2048 MiB`，铺满 `0x80000000..0x1_00000000`，`constexpr static_assert` 守完备/对齐/连续/收在 4 GiB/装得进 L3），`kMaxBo` 1024→**2048**、`kTotalQueues` 64→**104**、`kL3Slots` 768→**1056**、`kMaxOpenRecords` 12→**40**、`kMaxExtents` 2048→**65536**（= 单 BO 最坏页数，v110 的 4000 页灰屏根因）；③ 新增 `services/A650LogPolicy.h`，`IsPureWaitFencePoll()` 六项判据只命中「`kIOReturnTimeout` + `kMethodWaitFence` + 长度合规 + `timeout_ns==0`」，命中才降 `LOG_DEBUG`，`timeout_ns>0` 保留完整 WARN/ERROR；实机 488.7 s 零 panic、`iss=ret=4151 errs=0 hangs=0`、`disp_dir=3713`、零 `pmap_assert_free`/零 `kMaxExtents`/零 `all 13 slots busy`/零 `0xe00002d6`；§0/§1.1/§2/§3.2/§7/§9.3/§10/§11.2 同步改写 |
| 2026-12-12 | **bring-up 时机改串行（`v104`，提交 `9e240ef`）**：新增 `patches/xnu/dagu-premodload-lock-order.patch`（动 `libkern/c++/{OSKext,OSMetaClass,OSRuntime}.cpp`，移植上游 `native-modload-lock-order` 并加 D1/D2 加固——`postModLoad` 只消费 `preModLoad` 交出的句柄、`OSRuntimeFinalizeCPP` 不再 `postModLoad(NULL)`），把「kext load 的 `sKextLock → sStalledClassesLock`」与「自注册类的反向顺序」统一成一个锁序；`package/drivers/Display/DaguDisplayGlue.cpp` 把晚期探针拆成 `daguDisplayLateProbeBody()` + 薄壳 `native_legacy_display_late_probe()`，末尾弱符号调 `dagu_gpu_late_start()`；`package/drivers/Adreno650/kernel/DaguGpuBringUpService.cpp` 删除 bring-up 线程，`start()` 只做 `SetMasks`/`ApplyBootArgs` 后返回 `true`，`dagu_gpu_late_start()` 同步/幂等/受 `dagu-gpu-start=1` 门控（实测 bring-up ~84 ms）；§0/§1.1/§11.1 同步改写 |
| 2026-12-10 | **M5-1 异步 `Submit` ✅（`v58`，提交 `3cde262`，11 文件 / +546 −60）**：`GpuCp` 增 `FenceProgress()`/`AsyncEnabled()`；`A650Cp` 读 `dagu-gpu-async`、维护 `issued_seq_`（release），`A650Ring` 抽出只读 `RingSpaceFor()` 供 `SubmitIbs` 先判空间再签 seq（防空号死锁）；`A650Submit` 入环成功即返回（不等 fence）；`A650UserClient` 提交前刷 cache / `WaitFence` retire 后复刷 / `BoFree` 在途 `Busy` / 关连接等不到 retire 跳过回收（红线 #4）；`A650Publish` 显示 fence 走 `FenceProgress`（`surf_target[0]=issued`，进度不可信一律未完成）、新增 `dagu_gpu_get_async_stats()`，USB `stats` 打 `async/iss/ret`；实机三采样 1:1:1、`sleeps` 约降 10×、零撕裂零故障；§0/§1.1/§2/§3.2/§4/§10/§11.2 同步改写 |
| 2026-12-10 | **GPU M6 真中断 ✅（`v56b`，提交 `fde98c4`）**：`kernel/irq/A650Irq.{h,cpp}` 接 GIC **SPI 300 / INTID 332**（level-high，`armcpu_spi_attach`），attach 保持 masked、`Start()` 清旧位后 unmask；新增 `kernel/irq/A650IrqShared.h` 存 `gFenceEvent` 令牌与 `__atomic` 计数（SPI 表无 detach ⇒ ISR 只引用内核生命周期静态对象，且 ISR 内不打日志）；`kernel/cp/A650Submit.cpp` fence 等待改 `assert_wait_timeout`/`thread_block` 零忙等，`services/A650Publish.cpp` 导出 `dagu_gpu_get_irq_stats()`、USB `stats` 末尾新增 `GPU-IRQ:` 行；实机 `gpu_fence == count == wakes` 1:1:1、`sleeps=1982`、`errs=0 hangs=0`；§0/§1.1/§2/§3.2/§10/§11.2 同步改写 |
| 2026-12-06 | **文档收敛到 A6**：`fl55` 全彩桌面后重写本文——§1.1 入口收敛为 `DaguGpuBringUpService.cpp` + `DaguGpuEntry.cpp`；§2 ZAP/`BoImport`/`SubmitManifest`/8 槽多客户端改为已实现；§6 订正 `AHB_FENCE_RANGE_0=0x802800A0` 并补 ZAP 事实；§9 历史压缩、§11 已结清项清空；`service/` 与 `diag/` 两份 README 已并入 §1.1/§10 后删除 |
| 2026-12-05 夜 | **A6 达成（`fl55`）**：ZAP 走 SCM **PAS 13** 加载 `a650_zap.elf`（`0x8681a000`, 1 页）+ `CP_SET_SECURE_MODE(0)`，`SECVID_TRUST_CNTL` 1→0；`fl53` 的 ring-full 回归与 `fl54` 的提交期 `ring timeout` 随之消失。真机 `backboardd`(slot 0)/`SpringBoard`(slot 1)/`WidgetRenderer_Default`(slot 2) 并发、18 次 1600×2560 swap、0 崩溃 0 fault |
| 2026-12-05 | **`fl52` 8 槽多客户端**：`kMaxPluginClients=8`、`kMaxBo=1024`、`kTotalQueues=64`、`kL3Slots=768`，槽位 VA 划窗（slot0 `0x80000000+512 MiB`，1..7 `0xA0000000..`），关闭前 `waitPendingWork`；同期落地 `BoImport`(16)（`kParamsHostImport` + `dc civac` via `phystokv`） |
| 2026-12-05 | **`fl49`/`fl50`**：接入 `AppleKeyStoreState`（`offline-key-events=1 aks=1`）+ 沙箱白名单补 `SpringBoard/CollectionsPoster/PosterBoard` ⇒ `liveactivitiesd` 崩溃归零、`SpringBoard` 解卡；`A650Publish` 单客户端硬拒暴露 |
| 2026-12-05 | **A5（`fl44`）**：`OwnedCoherent → wb=1,share=3 (leaf=0xf47)`，首个真实 IB 4420 B/1105 dwords **207 µs** 消费、`WaitFence` 1 poll、`faults=0` |
| 2026-12-05 | **M3.7（`fl43`）**：`sRGB` + XR10→RGBA16F 前端 + iOS 17 `pipelineLibrary:` SPI 跨过 `'b3a8'`，`crashed: backboardd=0`，首次客户端 `SubmitIbs` 到达 |
| 2026-12-04/05 | `fl36` G1（4 KiB 粒度）、`fl37` G2（连接实例归属）、`fl39/fl40-42` M3.7+M4 内核前置、`fl45-48` UFS TOCTOU 假超时根除 |
| 2026-12-04 | **SK-01..SK-05 完成**并逐项真机验证（符号守恒 + bring-up 逐行 diff）；架构审计 43 条差距入库 |
| 2026-12-03 夜 | **floor 绕过（V0-b）**：设备仓自建桥接变体，`vkCreateDevice` 首次发生；`kL3Slots` 16→96 让 6 MiB BO 映射通过 |
| 2026-12-03 | **GPU↔UFS 四层解耦**（`NativeUfs.cpp` 零 GPU 引用）；ABI 移植到官方 **v2/20 方法**（`Submit` 改指针不拷栈）+ 隧道 + `0xC0DE` mailbox + `AGXAccelerator : IOAcceleratorES` 发布成功；本文按"现状优先"重写 |

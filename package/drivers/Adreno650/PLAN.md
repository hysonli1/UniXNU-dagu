# GPU 主线计划与进度（Living）

> 这是**计划与进度**的唯一权威文档；架构、模块划分、调用链见 [`ARCHITECTURE.md`](ARCHITECTURE.md)。
> 规则：每次推进**就地修订**对应小节，并在 §7 变更记录留一行；**不要只在文末追加**。
> 时间基准：北京时间。最近更新：**2026-12-12**（**GPU 架构优化四阶段全部收官 `v117`**：
> Phase 0 只读体检 → Phase 1 **`v115b`** 观测底座 + P0 止血（`DebugTrace v2` + `dagu-trace.py`/`dagu-cdc.py`、
> `ddr_vote=1`、4 条带 SMR、O(1) L3 LUT、批量 `MapExtentsVm`、`maint_pins` 锁外刷 cache）→
> Phase 2 **`v116`** 缓存/清单/状态页 + **CP 环内硬件切表 `0x53`**（首跑 PASSED、`CacheMaint` 2,629 → 292 ms
> = **9.0×**、`WaitFence` −48.5%、`VmDrain` 归零、退休 skip 87.9%、**21 分钟零故障**）→
> Phase 3 **`v117`** 目录收拢 5 块 + 70 用例按域拆 5 TU（真机冒烟 `up=642.2 s` 全 PASS）。代码仓 `f39f27f`
> 已推 `origin/main`。**随后 FPS 冲刺两版连续收官**：**`v118`** 显示 Fence-Watch 中断唤醒 + 惰性退休刷新 +
> keep-clean-tag + `CacheMaint` 拆 `Pub`/`Acq`（`CacheMaintPub` 356.42 → **1.19 ms**、skip **95.3%**）→
> **`v119`** 移植上游 Adreno740 `owner_uncached` pmap 判据（`CacheMaint` 总 **2,629 → 6.58 ms = 400×↓**、
> `backboardd` `Acq` 仅 **0.21 ms**、整套内核 GPU 驱动 **~2.6% 单核**）⇒ **内核侧已见底，剩余 4.7–6.3 ms
> 帧间隔在用户态**。**下一里程碑 = M7 余项**：动态频率 DCVS + **用户态** 120 Hz 冲刺（内核侧 `CacheMaint`/
> `FenceWait` 两条都已拆完）。
> 上一版（2026-12-10）：**M5-1 / 异步 `Submit` ✅ `v58`**（提交 `3cde262`，11 文件 / +546 −60）——
> `dagu-gpu-async=1` 时 `SubmitIbs` 入环即返、完成等待交给客户端 `kMethodWaitFence`，显示端改问
> `A650Cp::FenceProgress()` 的 `issued`/`retired`，配 cache / 显示 fence / BO-drain 三道护栏；
> `gpu_fence == count == wakes == iss == ret`、`sleeps=76`（同 `count=314` 时同步 `766`）、`errs=0 hangs=0`。
> A6 全彩桌面基线仍为 `fl55`；M4-C / GPU M6 真中断 `v56b`（`fde98c4`）为其前置。

---

## 0. 一句话现状

**GPU 全链路可用、已出全彩桌面，并跑完一轮「量化调优」**：GMU 冷启动 → CP 自检 → SMMU（**每进程页表**）→
**ZAP(PAS 13)** → IOKit 发布 → 13 槽多客户端 → `BoAlloc/BoMap/BoCpuMap` → `Submit`（异步）/ `WaitFence`（真中断）
→ 合成器 swap。`v117` 起 `package/drivers/Adreno650/` 定型 5 块（`include/ services/ kernel/ diag/ tests/`，见 §5.5）。
`v117` 真机冒烟 `up=642.2 s`：零 err / hang / fault / poison，`cp_sw=143`、skip 率 89.3%、`iss=ret=2708`、
`disp_dir=disp_ret=3002`。**`v118`/`v119` 帧率冲刺两版真机验收均通过**（`v119`：`up=367.4 s`、`iss=ret=2370`、
`disp_dir=disp_ret=2117`、`vm_sw=cp_sw=154(drain=0)`、0 故障）⇒ **内核侧已见底**：`CacheMaint` 总
**2,629 → 6.58 ms（400×↓）**、`SubmitIbs` 均 10 µs、显示 IRQ 唤醒 60–110 µs、驱动仅 **~2.6% 单核 CPU**。
**帧率仍未跑满 120 Hz**，但剩余 **4.7–6.3 ms** 帧间隔已不在内核（在用户态合成/编码）⇒ M7 转用户态冲刺。

| 项 | 状态 |
|---|---|
| 内核 bring-up | ✅ 真机验证（`fw_init=0x100` → GX → CP 自检 `0x5AFE1234` → fence → 发布） |
| ABI v2 / 隧道 / mailbox | ✅ 插件能连上并调用全部已实现方法 |
| Metal 设备创建 | ✅ fl36 起稳定（UI 进程逐个建出设备） |
| 首个 `Submit` / A5 | ✅ **fl44/fl48**：`0xF47` WB-IS，`SubmitIbs` 207–218 µs，`WaitFence` 1 poll、`faults=0` |
| BO 4 KiB 粒度（G1） | ✅ fl36：`0x5000` 原样分配、127 次 `BoMap`、0 重叠 |
| 连接归属回收（G2） | ✅ fl37/fl38：0 次内核方法错误 |
| 帧缓冲改 sRGB BGRA8（M3.7） | ✅ fl43：`crashed: backboardd = 0`，logo 消失由 GPU 合成器接管 |
| 稳定性（`uptime ≈ 80 s` 假超时） | ✅ fl48（commit `2c831dd`）：`TransferPoll.h` 重查 + 5 s 超时 |
| `AppleKeyStoreState` / `liveactivitiesd` | ✅ fl49：崩溃归零，`SpringBoard` 解卡（不再记 commit 哈希） |
| 多客户端（槽位 / BO / 队列 / L3） | ✅ **fl52** 8 槽 → **`v111` 13 槽**：`kMaxPluginClients=13`、`kMaxBo=2048`、`kTotalQueues=104`、`kL3Slots=1056`、`kMaxOpenRecords=40` |
| ZAP（安全模式） | ✅ **fl55**：PAS 13 + `CP_SET_SECURE_MODE(0)`，`SECVID_TRUST_CNTL` 1→0 |
| **A6 全彩桌面** | ✅ **fl55 / `boot-fl55-20261205-2310.img`** |
| **M6 真中断（GIC SPI 300）** | ✅ **`v56b`（`fde98c4`）**：`spi 332 attached → unmasked`、`gpu_fence == count == wakes` 1:1:1、`sleeps` 真睡眠、`dagu-gpu-irq=0` 可回退轮询 |
| **M5-1 异步 `Submit`** | ✅ **`v58`（`3cde262`）**：`dagu-gpu-async=1` 入环即返（不再等 fence）、显示端 `FenceProgress()` 取 `issued`/`retired`、cache 与 BO-drain 护栏；`gpu_fence == count == wakes == iss == ret`、阻塞等待约降 10×、`dagu-gpu-async=0` 可回退同步 |
| **GAP-22 每进程 GPU 页表** | ✅ **`v115` + `v116`**：每插件连接一张页表（vm/ASID ≥ `kFirstProcVm=16`）、共享只读内核子树 L1[1]、切 VM 只发 `TLBIASID`、2 MiB block + 空 L3 即时回收；`SelfTestPerProcIsolation` 真机 PASSED（**Cp 模式 0 降级**） |
| **CP 环内硬件切表（`0x53`）** | ✅ **`v116`**：`CP_SMMU_TABLE_UPDATE` 9 词包排进 ring 换 `CB0.TTBR0`，kick 后回读硬件做探针 `PASSED (ttbr0=0x100000dcdde000)`；未生效 fail-closed 回 CPU 切表（`dagu-gpu-ttbr=cpu`） |
| **方法 19 / 20 / 21** | ✅ **`v116`**：`SubmitManifest`(19) + `GetSurfaceGen`(20) + Seed-Skip（`kParamsSubmitManifestSeed` bit4）+ 只读 `StatusPage`(21)（`IOConnectMapMemory64('STAT')`）；三个 boot-arg 可单独回退 |
| **退休队列 `CacheMaint` 去重** | ✅ **`v116`**：`hw_retired <= software_retired` 一次比较即跳维护，skip 率 **87.9%**（`v117` 89.3%）；`CacheMaint` 2,629 → **292.24 ms（9.0×）** |
| **观测底座（`DebugTrace v2`）** | ✅ **`v115b`**：40 B × 4096 槽环形、`CNTVCT_EL0`，配 `_work/tools/forensics/dagu-trace.py`（json/svg/db）与 `dagu-cdc.py`（`stats`/`watch`/**`fps`**/`loglevel`/`thr`/`sym`） |
| **长稳（21 分钟）** | ✅ **`v116`**：`up=1274.9 s`、`iss=ret=6568`、`disp_dir=disp_ret=5961`，0 err / hang / fault / Timeout / poison / free refused / panic |
| **目录定型 + host 测试** | ✅ **`v117`（`f39f27f`，已推 `origin/main`）**：5 块结构 + 70 用例按域拆 5 TU（`test_main/test_smmu/test_cp/test_bo/test_publish`）+ kit `gmu_startup_host_test.c`，`run-host-tests.sh` EXIT=0 |
| **v118 帧率冲刺** | ✅ **`v118`（`251d8c65…`）**：显示 Fence-Watch 中断唤醒（`0.10–0.70 ms` 唤醒 `DirectScanout`）、惰性退休刷新、keep-clean-tag、`CacheMaint` 拆 Pub/Acq；`CacheMaintPub` 356.42 → **1.19 ms**、skip **95.3%**、`FenceWait` 晚醒 p50 861 → 68 µs；98 分钟零故障（`up=5868.5 s`） |
| **`v119` `owner_uncached` 判据** | ✅ **`v119`（`cc79974b…`，代码 `ef00d23`）**：移植上游 Adreno740 `NativeAdrenoPagesUncached`（`dagu-gpu-uncached-gate`，默认 1）；`CacheMaint` 总 **2,629 → 6.58 ms（400×↓）**、`backboardd` `Acq` 0.21 ms、`SubmitIbs` 均 10 µs、驱动 **~2.6% 单核**，`up=367.4 s` 0 故障 |

---

## 1. 目标与验收

**总目标**：让 iPadOS 的 Metal 应用在我们的 GPU 驱动上跑起来（先"能提交、能出帧"，再"稳、快"）。

| 级别 | 判据 | 现状 |
|---|---|---|
| A1 | 内核侧 GPU 上电 + CP 自检通过 | ✅ |
| A2 | IOKit 发布 + 插件连上（`matching IOAcceleratorES -> 1`） | ✅ |
| A3 | Metal 设备创建成功且**进程不崩** | ✅ fl43 |
| A4 | 出现首次 `CreateQueue`/`Submit`（我方日志可见） | ✅ fl43 |
| A5 | CP 消费提交、fence 回信号、无 fault | ✅ fl44（207 µs / 1 poll / faults=0） |
| **A6** | **屏幕出全彩桌面（`SpringBoard` UI + 多进程并发）** | ✅ **fl55（2026-12-05 23:10）** |
| **A7（M5/M6）** | 异步 `Submit` + 真中断 + 每进程页表，持续帧率与稳定性 | 🔶 **能力项全绿**：真中断 ✅ `v56b`（M6）、异步 `Submit` ✅ `v58`（M5-1）、每进程页表 ✅ `v115`/`v116`（GAP-22）、21 min 零故障 ✅ `v116`；**仅剩帧率** 73.7/120 → 归 M7 |
| **A8（M7）** | 动态频率 DCVS + 显示帧率跑到 `disp_hz`（120 Hz）+ 长时稳定性 | 🔶 DDR 投票 ✅ / 硬件切表 ✅ / `DebugTrace v2` ✅；**DCVS 与 120 FPS 冲刺未完成** |

---

## 2. 里程碑路线

| 里程碑 | 内容 | 状态 | 对应镜像 |
|---|---|---|---|
| M0 | 骨架拆分（SK-01..SK-05）+ 架构收敛 | ✅ | sk01..sk05 |
| M1 | fill 第一批（GAP-01/02/04/13a/17） | ✅ | fl01 |
| M2 | 日志/取证基础设施（可见性、心跳、解码器、v6 持久日志） | ✅ | fl03 → fl07 |
| M3 | Metal 设备创建后不崩 | ✅ | fl30 → fl34 |
| M3.5 | R1/G1：BO 4 KiB 粒度 | ✅ fl36 | fl34 定因 |
| M3.6 | G2：归属改连接实例 | ✅ fl37 | fl36 定因 |
| M3.7 | 跨过 QuartzCore `'b3a8'` XR10 管线拒绝 | ✅ fl43 | fl40 → fl43 |
| M4 | 首个真实 `Submit` 无错完成（A5） | ✅ fl44/fl48 | fl44 |
| M4.5 | A6 前置：KeyStore + 8 槽多客户端 + ZAP | ✅ fl49/fl52/fl55 | fl49 → fl55 |
| **M5** | **异步 `Submit`（Job 表）、每进程 GPU 页表、cache 维护、`GetSurfaceGen`** | ✅ **全部结清**：M5-1 异步 `Submit` ✅ `v58`（cache / 显示 fence / BO-drain 护栏）→ GAP-22 每进程页表 ✅ `v115`/`v116`（+ 环内硬件切表、`SubmitManifest`(19)/`GetSurfaceGen`(20)/`StatusPage`(21)、退休去重） | `boot-v58-gpu-async-m5-20261210.img`、`boot-v115b-…0808.img`、`boot-v116-…1201.img` |
| M6 | 真中断（GIC SPI 300）+ 去掉轮询 | ✅ **`v56b`**（`v115b` 起 ISR 计数进 `DebugTrace v2`） | `boot-v56b-gpu-irq-zeropoll-20261210.img` |
| **M7** | 性能与稳定性（DCVS/DDR 投票、诊断加固、长时间跑机） | 🔶 **已落地**：`ddr_vote=1`（DDR 投票）+ `CP_SMMU_TABLE_UPDATE(0x53)` 环内硬件切表 + `DebugTrace v2` + **21 分钟零故障**稳跑；**剩**：动态频率 **DCVS** + 显示帧率 **73.8 → 120 FPS** 冲刺（新 #1 = `FenceWait`） | `boot-v116-…1201.img`（21 min）、`boot-v117-…1857.img`（结构定型） |

---

## 3. M3.7 `'b3a8'` 战役（已结案，10 行摘要）

`backboardd` 的 `SIGABRT` 三次归因迭代：**先是 BO 误杀（G2，fl36/fl37）→ 再是偏好开关（fl38，证伪）
→ 最终是显示色域**。`.ips` 逐字指向 `CA::OGL::MetalContext::create_pipeline_state`，
`spec=Pb3a8Xm_TlubA2Xhf_Isrc`、`luma_boost_lph` 在 `Color(0)` 上 `Unsupported(Format, NotImplemented)`
——即 **XR10 附件的 framebuffer fetch**，`metal2vulkan` 在任何设备上都不实现该组合。
修法两层：① `/product/artwork-display-gamut = "sRGB"`（`board.toml`，同 A650 的 `gts7xlwifi` 先例）；
② 前端补丁把 `XR10 550..555 → RGBA16Float` + iOS 17 `pipelineLibrary:` SPI + `renderStderr=false`。
`fl43` 实机 `crashed: backboardd = 0`，logo 消失、GPU 合成器接管 ⇒ **结案**。

> 完整取证（3 份 `.ips` 原文、`floor` 缺项全量、`j716f` 时间线对照）见 `_work/modules/gpu/evidence/`
> 与 `_work/modules/gpu/gpu-audit-master.md`；本文件不再复述。

---

## 4. 未完成缺陷清单

| 编号 | 严重度 | 内容 | 状态 |
|---|---|---|---|
| GAP-03 | P0 | `Submit` 异步化：入环即返 + 完成等待分离 + 超时/BO 生命周期护栏 | ✅ **M5-1 `v58`（`3cde262`）**：`dagu-gpu-async=1`；环满不烧号、2 s 超时锁 `poisoned_`（Job 表/完成队列未单列） |
| GIC | P1 | ~~中断仍轮询~~ ✅ **`v56b` 真中断**：GIC SPI 300 ⇒ INTID 332（`armcpu_spi_attach`），ISR 读 `0x201` + 写 `0x37` 应答 + `thread_wakeup`；fence 等待零忙等（`thread_block`），`dagu-gpu-irq=0` 可回退轮询 | ✅ 已结清（M4-C `v56b` / `fde98c4`） |
| VM | P1 | ~~全局单一 VM/arena，缺每客户端地址空间（GAP-22）~~ → 每进程页表（vm/ASID ≥ `kFirstProcVm=16`、共享只读内核子树、`TLBIASID`-only、2 MiB block）；`SelfTestPerProcIsolation` 真机 PASSED、0 降级 | ✅ **已结清（`v115`/`v116`）** |
| INFO | P2 | `gmem_base = 0`（Turnip 会消费该字段） | ❓ 待查 |
| PWR | P2 | **DDR 投票已完成**（`dagu-gpu-ddr-vote=1`，`v115b` 起 GMU→RPMh 投带宽，0 = 回退"无带宽档"）；**仅剩动态频率 DCVS** | 🔶 M7 |
| SG | P2 | ~~`GetSurfaceGen`(20) 未实现~~ → `v116` 起宣告方法 20 + `SubmitManifest`(19) + Seed-Skip | ✅ **已结清（`v116`）** |
| FPS | P1 | **内核侧已见底（`v119`）**：`CacheMaint` 总（Pub+Acq）**2,629 → 6.58 ms（400×↓）**、`backboardd` `Acq` 仅 **0.21 ms**、`SubmitIbs` 均 10 µs、显示 IRQ 唤醒 60–110 µs，整套内核 GPU 驱动仅占 **~2.6% 单核 CPU**；`Swap→Retire` 配对 p50 `9.17 ms`、相邻 `Retire` 间隔 p50 `8.74 ms`、相邻 `Swap` `≤9 ms` 占 **30.7%**（73/238）⇒ **剩余 4.7–6.3 ms 帧间隔在用户态** | ⏳ **M7 转用户态冲刺** |
| AB | P3 | A/B 预留开关（**默认全关**，只做回归对比、不进产品路径）：`dagu-gpu-large-pages`（2 MiB Block 大页）、`dagu-gpu-l3-reclaim`（空 L3 回收）、`dagu-gpu-actlr`（CB ACTLR = `qcom,actlr 0x32B`） | 🅿 保持默认关 |
| SB2 | P2 | `mediaserverd` 沙箱拒绝（`deny(1) iokit-open-user-client`） | ⏳ 非 GPU 主线 |
**已结清（不要再查）**：F1(UAF)、F2(owner 校验)、F3/C2(锁)、C1/C3/C4/C6/C6'、E1(错误码契约)、
GAP-01/02/04/07/09/10/13a/17、G1(4 KiB)、G2(连接实例)、DBG1(调试开关)、M3.7、A5、ZAP、**GIC/M6 真中断（`v56b`）**、
**GAP-03 异步 `Submit`（`v58`）**、**VM/GAP-22 每进程页表（`v115`/`v116`）**、**SG/`GetSurfaceGen`(20)（`v116`）**。

---

## 5. 证据与工具

### 5.1 构建与发布

```bash
GPU_ADDON=<addon.bin> GPU_EXTRA_CDHASH=<hash> CLANG_BIN=/opt/local/libexec/llvm-20/bin \
  bash _work/tools/build/build-all.sh kernel-boot
# 产物发布到 ../gen/img/boot-<tag>-<日期时间>.img + sha256
```

### 5.2 镜像谱系（关键 17 条；完整表在 git 历史）

| 镜像 | 目的 | sha256 |
|---|---|---|
| fl36 | G1 验证（4 KiB 粒度）+ 停机落盘钩子 | 2af395df |
| fl37 | G2 修复（连接实例归属）；`.ips` 定位 `'b3a8'` | a5b12d21 |
| fl43 | **M3.7 通过**：`crashed: backboardd=0`、首次客户端 `SubmitIbs` | eb746092 |
| fl44 | **A5 通过**：`0xF47` WB-IS、207 µs 完成、0 fault | f86e8683 |
| fl48 | 根除 `uptime≈80 s` UFS 假超时 | ff6e1f88 |
| fl49 | `AppleKeyStoreState` + 沙箱白名单补 `SpringBoard` | — |
| **fl52** | **8 槽多客户端**（`kMaxPluginClients=8` / `kL3Slots=768` / `kMaxBo=1024` / `kTotalQueues=64`）+ `BoImport`；8 槽全用上，`crashed` 仅 `AegirPoster` 1 次 | 65215757 |
| fl53 | 同内核重打 payload：**ring-full 回归**——`RingEnqueue() ring full: wptr=226 rptr=240 need=26`（`rptr` 越过 `wptr`）+ `Submit failed: Busy` | ec11fe3b |
| fl54 | ring-full 消失，`Submit` 进 CP 但立即 `RingTimeoutDiag` + `CP poisoned`（`rbbm_int=0x10900200`）⇒ 指向 CP 安全模式 | 0be5c2e3 |
| **fl55** | **ZAP(PAS 13) + `CP_SET_SECURE_MODE(0)`：A6 全彩桌面达成** | **2ec3aef7**（`boot-fl55-20261205-2310.img`） |
| **v56b** | **M4-C / GPU M6 真中断**：GIC SPI 300（INTID 332）真接线 + fence 零忙等 `thread_block` + `GPU-IRQ` 计数；`gpu_fence == count == wakes` 1:1:1、`sleeps=1982`、`errs=0 hangs=0` | **50144db6**（`boot-v56b-gpu-irq-zeropoll-20261210.img`，`169,926,656 B`） |
| **v58** | **M5-1 异步 `Submit`**：`dagu-gpu-async=1` 入环即返 + 显示 fence/cache/BO-drain 护栏；`gpu_fence == count == wakes == iss == ret`、`sleeps=76`（同 314 提交，约 10×↓）、零撕屏/零故障 | **89eaf424**（`boot-v58-gpu-async-m5-20261210.img`，`169,926,656 B`） |
| **v115b** | **Phase 1 观测底座 + P0 止血**：`DebugTrace v2`（40 B × 4096 槽）+ `dagu-trace.py`/`dagu-cdc.py`、`ddr_vote=1`、4 条带 SMR、O(1) L3 LUT、批量 `MapExtentsVm`、首次映射免 TLBI、小区间 `TLBIVAL`、`WriteWptrFenced` 退避+死线、`maint_pins` 锁外刷 cache（真机拦下 **151 次**并发 `BoFree`）；进桌面 **~145 s**（`v114` 335 s）、体感 ~70 FPS、零 fault/timeout/poison | **c5a9f0d3**（`boot-v115b-gpu-p0-trace-20261212-0808.img`，`169,926,656 B`） |
| **v116** | **Phase 2 缓存/清单/状态页 + CP 环内切表**：`CP_SMMU_TABLE_UPDATE(0x53)` 首跑 **PASSED**（`ttbr0=0x100000dcdde000`，0 降级）；`CacheMaint` 2,629 → **292.24 ms（9.0×）**、`WaitFence` −48.5%、`VmDrain` **0**、`SubmitIbs` 均 11 µs、退休 skip 率 87.9%（`cp_sw=389 flush=16188 skip=117632 retire=6566 flags=0xf`）；**21 分钟**长稳零故障 | **17652b23**（`boot-v116-gpu-p1-cache-cp-smmu-20261212-1201.img`，`169,926,656 B`） |
| **v117** | **Phase 3 收官（纯结构、零行为变化）**：`package/drivers/Adreno650/` 收拢 5 块（`include/ services/ kernel/ diag/ tests/`）+ 70 用例按域拆 5 TU；真机冒烟 `up=642.2 s` 全 PASS（`cp_sw=143`、skip 率 89.3%、`iss=ret=2708`、`disp_dir=disp_ret=3002`），零 err/hang/fault/poison；`f39f27f` 已推 `origin/main` | **a956bcaa**（`boot-v117-gpu-phase3-reorg-20261212-1857.img`，`169,926,656 B`） |
| **v118** | **FPS 冲刺①：显示 Fence-Watch 中断唤醒 + 惰性退休刷新 + keep-clean-tag + `CacheMaint` 拆 `Pub`/`Acq`**：`CacheMaintPub` 356.42 → **1.19 ms（−99.7%）**、全局 skip 率 89.3% → **95.3%**、`FenceWait` 晚醒 p50 861 → **68 µs（12.7×）**、`Swap` p50 12.92 → 10.82 ms、`Retire` p50 9.69 → 8.80 ms；**98 分钟**零故障（`up=5868.5 s`、`iss=ret=16424`、`disp_dir=disp_ret=15905`、`vm_sw=cp_sw=364(drain=0)`） | **251d8c65**（`boot-v118-gpu-fps-sprint-20261212-2101.img`，`169,926,656 B`） |
| **v119** | **FPS 冲刺② / 内核侧收底：`owner_uncached` pmap 判据**（移植上游 Adreno740 `NativeAdrenoPagesUncached`）：全屏面 **4000 页**均非可缓存 ⇒ 免 `dc civac`；`CacheMaint` 总 **2,629 → 6.58 ms（400×↓）**、`backboardd` `Acq` **0.21 ms**、`SubmitIbs` 均 **10 µs**、驱动 **~2.6% 单核**；`up=367.4 s`、`iss=ret=2370`、`disp_dir=disp_ret=2117`、0 故障 | **cc79974b**（`boot-v119-gpu-uncached-gate-20261212-2340.img`，`169,926,656 B`） |

### 5.3 日志（真机）

- 持久窗口：`package/core/Common/bootlog/BootLog.cpp`，`first_lba=30641920`、`window_blocks=8192`；
- 导出解码（**必须用新解码器**，它会解出块尾残留的"上一次启动"日志）：
  ```bash
  python3 _work/tools/forensics/bootlog-tools/decode-window.py --decode <log.bin> --out /tmp/salvage
  ```
- 心跳：`dagu-watch=1` ⇒ 每 5 s `[dagu] beat t=… store: rd=… wr=… err=…`，区分"安静"与"挂死"；
- **状态块 step 通道**（硬复位后唯一可读）：`state.txt` 的 `step_seq/step_id/step_kind/step_code/step_arg`；
  判据：`panic_attempts==0` + 屏幕像 panic ⇒ **硬复位**，只能靠 step 通道看"最后一步"；
- 停机/非 panic 出口的落盘钩子：`patches/xnu/dagu-log-kprintf-panic.patch`（`panic_trap_to_debugger` /
  `DebuggerWithContext` / `dagu_halt_flush`）。判据：屏幕有 `MACH Reboot` 但日志里没有 ⇒ 钩子没跑到；
- userspace 日志：`~/Desktop/work/unixnu/tools/read-ios-logs.sh --grep boot-args`（需 `/Volumes/dagu-data` 已挂载）。

### 5.4 Data 卷取证（**24 秒**，不要裸扫 32 GiB）

```bash
python3 ~/Desktop/work/unixnu/tools/dagu-data-mount.py    # 重建挂载到 /Volumes/dagu-data
python3 ~/Desktop/work/unixnu/tools/dagu-data-mount.py --unmount
```

崩溃报告：`/Volumes/dagu-data/mobile/Library/Logs/CrashReporter/*.ips`；符号化：
`ipsw dyld a2s <dyld_shared_cache_arm64> <addr>`。
> ⚠ 陷阱：`dagu-data-mount.py` 重建卷里 **seed 自带但运行期未重写的文件显示为全 0**，
> 不能用来验 seed 内容——必须从 `.dbr`/`payload.img` 里抽。

### 5.5 目录布局（`v117` 五块；架构细节见 `ARCHITECTURE.md` §0.1）

```text
package/drivers/Adreno650/
├── include/    跨层冻结契约：A650Abi.h / A650Layout.h / A650Regs.h / A650SmmuRegs.h / Gpu*.h
├── services/   IOKit 对外层：AGXAccelerator / A650UserClient / A650Publish / A650StatusPage.h /
│               A650Retire.h / A650LogPolicy.h；bo/ = A650BoArena.* + A650BoCache.*（两编译单元）
├── kernel/     硬件核心层：GpuDevice.* / GpuPlatformData.* / DaguGpuEntry.cpp / DaguGpuBringUpService.cpp
│               直放本层根，下分 board/ smmu/ gmu/ cp/ irq/ zap/ memory/
├── diag/       DaguTrace.*（`DebugTrace` 出口）+ A650Diag.* + A650ReturnPolicy
└── tests/      按域 host 单测：test_main / test_smmu / test_cp / test_bo / test_publish（70 用例）
                + run-host-tests.sh + gmu_startup_host_test.c（kit GMU 启动表）
```

依赖方向单向：`services/ → include/ ← kernel/`。**旧路径对照**（本文 2026-12-12 之前的历史条目仍用旧名，
不要按旧路径找文件）：`cp/` `irq/` `smmu/` `gmu/` `zap/` `board/` → `kernel/<同名>/`；`power/A650Power.*` →
`kernel/board/`；`service/` → `services/`（BO 两类再拆 `services/bo/`）；`smmu/A650Vm.h` 接缝并入
`smmu/A650Smmu`；`tests/gpu_host_tests.cpp` → `tests/test_{main,smmu,cp,bo,publish}.cpp`（用例数 70 → 70，零删减）。
**仓库级目录重整（2026-12-17）**：模块包统一到 `package/drivers/<Mod>/`、公共底座到 `package/core/`、
SoC 层到 `package/soc/Qcom/`、脚本到 `scripts/dagu/{macho_gate.py,userland/}`（`dagu-gpu-metal-*-variant.py`
已在 `userland/` 下）；本文更早条目沿用的旧分层写法仅为追溯。

---

## 6. 工作约定（硬性）

1. **证据优先**：任何结论要么带 `文件:行`，要么写"未确认"；**禁止"可能是/应该是"**；
2. **不猜就摇人**：有疑问先派专家做专题分析（取证/审计/机制研究），拿证据再改代码；
3. **单线构建**：不同时跑两个 `build-all.sh`（会抢 `out/`）；
4. **每步三验**：host PASS → 内核 `BUILD=0` → 真机日志判读；
5. **文档同步**：结构改动当步更新 `ARCHITECTURE.md` + 本文件 §7；
6. **版本管理**：`git add` 只加具体源文件，一个提交一件事。

---

## 7. 变更记录

> 历史条目里的旧路径写法见 §5.5「旧路径对照」；正文与本节已按 2026-12-17 现行目录改写，旧名仅用于追溯。

| 日期 | 事件 |
|---|---|
| 2026-12-12 23:48 | **`v119` `owner_uncached` 判据 ✅（真机验收）**：移植上游 Adreno740 `NativeAdrenoPagesUncached()`（`NativeAdrenoCpu.cpp:28-41`）的结论 —— `A650BoArena` Map 时**锁外**逐页探 pmap（`VM_MEM_NOT_CACHEABLE`），整笔 BO 全为 write-combined 时直接免掉 `dc civac`（`needs_cache_maint=false`）；`dagu-gpu-uncached-gate`（默认 1）= 0 时**连探测都不做**、精确回退 `v118`；**fail-closed**：任一条带有一页可缓存即判 false 并照旧维护。真机 `[151.69s] v119 uncached-gate: gate=1 owner_uncached=1 pages=4000 attr=0x17 needs_maint=0`（4000 页 = `1600×2560×4` 全屏面，`attr=0x17` 即非可缓存）；`up=367.4 s`、`iss=ret=2370`、`disp_dir=disp_ret=2117`、`vm_sw=cp_sw=154(drain=0)`、0 err/hang/fault/poison。**量化（`gen/trace/v119-fps/trace.db`，整帧 `events` 口径）**：`CacheMaint` 总计（Pub+Acq）由 `v115b` **2,629 → 6.58 ms（400×↓）**（`CacheMaintPub` 4.02 + `CacheMaintAcq` 2.56，其中 `backboardd` pid 59 仅 **0.21 ms**）；`SubmitIbs` 均 **10 µs**、显示 IRQ 唤醒 **60–110 µs**；`Swap→Retire` 配对 p50 **9.17 ms**、相邻 `Retire` 间隔 p50 **8.74 ms**、相邻 `Swap` `≤9 ms` 占 **30.7%**（73/238）⇒ 整套内核 GPU 驱动仅 **~2.6% 单核 CPU**，**剩余 4.7–6.3 ms 帧间隔在用户态**。host 单测 `run-host-tests.sh` EXIT=0 PASS（新增 `V119OwnerUncachedGate()` 1 用例 / 4 子场景：无钩子零回归、全非可缓存免维护、`gate=0` 回退、混合页 fail-closed）。镜像 `gen/img/boot-v119-gpu-uncached-gate-20261212-2340.img`（`169,926,656 B`，SHA-256 `cc79974b…445fc`，`kernel.macho` `19264e78…`，`__GLOBAL__sub_I_`=110、`MaintainByDescriptor`=0）。代码仓 `ef00d23`。§0/§4/§5.2 同步改写 |
| 2026-12-12 22:45 | **`v118` 帧率冲刺 ✅（真机验收）**：显示 **Fence-Watch 中断唤醒**（`0.10–0.70 ms` 唤醒 `DirectScanout`，不再等定时器 tick）+ **惰性退休刷新** + **keep-clean-tag** + `CacheMaint` 拆 `Pub`/`Acq`；`CacheMaintPub` 356.42 → **1.19 ms（−99.7%）**、全局 skip 率 89.3% → **95.3%**、`FenceWait` 晚醒 p50 861 → **68 µs（12.7×）**、`Swap` p50 12.92 → 10.82 ms、`Retire` p50 9.69 → 8.80 ms。真机长稳 **98 分钟**：`up=5868.5 s`、`iss=ret=16424`、`disp_dir=disp_ret=15905`、`vm_sw=cp_sw=364(drain=0)`，0 err / 0 hang；3 个 display-watch 强符号反汇编核验通过。**新 #1**：`CacheMaintAcq` 在 `backboardd` 的 `WaitFence` 仍每帧刷 4000 页（15.625 MiB = `1600×2560×4`），均 **1.56 ms**、186× = **290.1 ms** ⇒ 直接催生 `v119`。镜像 `gen/img/boot-v118-gpu-fps-sprint-20261212-2101.img`（`169,926,656 B`，SHA-256 `251d8c65…34173`，`kernel.macho` `5bf8a042…`，`__GLOBAL__sub_I_`=110、`MaintainByDescriptor`=0）。代码仓 `76d86b5` + `45db703`。§0/§4/§5.2 同步改写 |
| 2026-12-12 | **Phase 3 收官 🏁（`v117`，本地 6 笔 `f9b86f0..f39f27f`，全部已推 `origin/main` `f39f27f`）**：`package/drivers/Adreno650/` 收拢 5 块 —— `include/`（冻结契约）/ `services/`（`AGXAccelerator`·`A650UserClient`·`A650Publish`·`A650StatusPage`·`A650Retire` + `bo/`）/ `kernel/`（`GpuDevice.*`/`GpuPlatformData.*`/`DaguGpuEntry.cpp`/`DaguGpuBringUpService.cpp` 直放根，下分 `board/ smmu/ gmu/ cp/ irq/ zap/ memory/`）/ `diag/`（`DaguTrace`/`A650Diag`/`A650ReturnPolicy`）/ `tests/`；`A650BoArena` 再拆 `services/bo/A650BoCache`（2 处 trace 编号改具名枚举）；70 个 host 用例按域拆 `test_main/test_smmu/test_cp/test_bo/test_publish`（**零删减**），`run-host-tests.sh` EXIT=0；`scripts/dagu/userland/dagu-gpu-*.py` 源清单与 `ARCHITECTURE.md`/`README.md` 同步，**`UniXNU/` 零改动、不新增脚本**。真机冒烟 `up=642.2 s` 全 PASS（`cp_sw=143`、skip 89.3%、`iss=ret=2708`、`disp_dir=disp_ret=3002`、0 err/hang/fault/poison）。镜像 `gen/img/boot-v117-gpu-phase3-reorg-20261212-1857.img`（`169,926,656 B`，SHA-256 `a956bcaa…0d8048`）。§0/§1/§2/§4/§5.2/§5.5 同步改写 |
| 2026-12-12 | **Phase 2 真机验收 ✅（`v116`，本地 `f9b86f0`/`c2aceb6`/`02cfe50`/`c05711b`）**：`CP_SMMU_TABLE_UPDATE(0x53)` 环内硬件切表**首跑 PASSED**（`ttbr0=0x100000dcdde000`，`SelfTestPerProcIsolation` 在 Cp 模式 0 降级）、方法 `StatusPage`(21)/`SubmitManifest`(19)+Seed-Skip/`GetSurfaceGen`(20) 宣告、退休队列 `hw_retired<=software_retired` 去重；`CacheMaint` 2,629 → **292.24 ms（9.0×）**、`WaitFence` −48.5%、`VmDrain` 归零、`SubmitIbs` 均 11 µs；**21 分钟**零故障（`up=1274.9 s`、`iss=ret=6568`、`disp_dir=disp_ret=5961`）。新 #1 瓶颈 = `FenceWait`（897.91 ms / 171 次）。镜像 `gen/img/boot-v116-gpu-p1-cache-cp-smmu-20261212-1201.img`（`169,926,656 B`，SHA-256 `17652b23…0576bf`）。§0/§1/§2/§4/§5.2 同步改写 |
| 2026-12-12 | **Phase 1 观测底座 + P0 止血 ✅（`v115b`）**：`DebugTrace v2`（40 B × 4096 槽、`CNTVCT_EL0`、`trace.dump` 分页 + CRC16-CCITT）+ `_work/tools/forensics/dagu-trace.py`（json/svg/db）与 `dagu-cdc.py`、`ddr_vote=1`、4 条带 SMR 路由、O(1) L3 LUT、批量 `MapExtentsVm`、首次映射免 TLBI、小区间 `TLBIVAL`、`WriteWptrFenced` 退避 + 死线、`LookupMany`、`maint_pins` 锁外刷 cache（真机拦下 **151 次**并发 `BoFree` 竞态，0 panic / 0 泄漏）；进桌面 **145 s**（`v114` 335 s）、体感 ~70 FPS、零 fault/timeout/poison。镜像 `gen/img/boot-v115b-gpu-p0-trace-20261212-0808.img`（`169,926,656 B`，SHA-256 `c5a9f0d3…3aa9fe`）。§0/§2/§4/§5.2 同步改写；同轮定位「跑不满 120 FPS」根因 = `CacheMaint` 占驱动 CPU 85%+ |
| 2026-12-10 | **M5-1 异步 `Submit` ✅（`v58`，提交 `3cde262`，11 文件 / +546 −60）**：`board.toml` 加 `dagu-gpu-async=1`；`cp/A650Cp.{h,cpp}` 读启动参数、新增 `issued_seq_` 与 `FenceProgress()`；`cp/A650Ring.cpp` 抽出只读 `RingSpaceFor()`，`SubmitIbs` **先判空间再签 seq**（环满不烧号，防空号死锁）；`cp/A650Submit.cpp` 入环成功后 release 抬 `issued_seq_` 并**直接返回**（不等 fence）；`service/A650UserClient.cpp` 提交前 `AcquireImportedWritesFor` 刷 cache、`WaitFence` retire 后复刷一次、`BoFree` 在途返回 `kIOReturnBusy`、`clientClose`/`free` 等不到 retire 跳过回收（宁泄漏不 SMMU TF）；`service/A650Publish.cpp` 三个显示 fence 导出改走 `FenceProgress`（`surf_target[0]` 填 `issued` 而非 0）、新增 `dagu_gpu_get_async_stats()` 供 USB `stats` 打 `async/iss/ret`。实机：`submit mode: async=1`；`t=213.7/217.2/229.5 s` `gpu_fence == count == wakes == iss == ret`（`314/427/594`）、`sleeps=76/110/115`（同 `count=314` 时同步 `v56b` 为 `766`）、`errs=0 hangs=0`；全机回归 120 Hz 零拷贝（`disp_dir==disp_ret==257`）/EPSS `mode=1`/sensor `0xf`/audio/usbmux 全绿，零 `ring full`/`ring timeout`/`Submit failed`/`cb0_fsr` TF；宿主 `Adreno650`（含 3 个新异步用例）+ `Usb`（2230 checks）全绿；镜像 `gen/img/boot-v58-gpu-async-m5-20261210.img`（`169,926,656 B`，SHA-256 `89eaf424…6ef6a7`）。§0/§1/§2/§4/§5.2 同步改写 |
| 2026-12-10 | **M4-C / GPU M6 真中断 ✅（`v56b`，提交 `fde98c4`，13 文件 / +769 −62）**：`irq/A650Irq.{h,cpp}` 用 `armcpu_spi_attach(332, edge=false, …)` 真接 GIC SPI 300（SPI 300 为 level-high），attach 期间保持 masked、CP 自检后 `Start()` 清旧位再 unmask；新增 `irq/A650IrqShared.h` 存 ISR↔提交路径的令牌与 `__atomic` 计数（因 SPI 注册表无 detach，handler 活到 platform shutdown，ISR 不得解引用 `A650Irq`/`GpuIo`）；ISR 只读 `RBBM_INT_0_STATUS(0x201)` + 写 `RBBM_INT_CLEAR_CMD(0x37)` 应答 + 风暴/挂死防护 + `thread_wakeup`，**ISR 内不打日志**；`cp/A650Submit.cpp` fence 等待改 `assert_wait_timeout` + `thread_block` 零忙等（降级路径仍走原 `SubmitGate` 轮询）；`service/A650Publish.cpp` 导出 `dagu_gpu_get_irq_stats()`，`Usb` 的 `stats` 末尾新增 `GPU-IRQ:` 一行。实机：`[35.217943] spi 332 attached: readback=0xa002 router=0x0 (masked until Start)` → `SelfTest` → `[35.396127] spi 332 unmasked (drained=0x0 isr=0)`；`t=192.9 s` `gpu_fence=314 count=314 wakes=314 sleeps=766`、`196.3 s` `370/370/899`、`208.6 s` `gpu_fence=805 count=805 wakes=805 sleeps=1982 errs=0 hangs=0 seen=0x100000`（`12.3 s` 内 435 次提交 / 224 帧 120 Hz 零拷贝直扫）；全机回归 120 Hz 零拷贝 / EPSS `mode=1` / sensor `0xf` / audio / usbmux 全绿；宿主 `Adreno650`（`-Wall -Wextra -Werror`）+ `Usb`（2230 checks）全绿；镜像 `gen/img/boot-v56b-gpu-irq-zeropoll-20261210.img`（`169,926,656 B`，SHA-256 `50144db6…a21fd4d`） |
| 2026-12-06 | **文档收敛到 A6**：把 §3（M3.7 `'b3a8'` 战役 ~120 行）压成 10 行摘要 + 证据指针；§0/§1/§2 全部改写为 `fl55` 全彩桌面；槽位/L3/queue 计数更新为 **8 / 768 / 64**；删除不可解析的 commit 哈希引用，改用 `fl49`/`fl50`/`fl52`/`fl55` 镜像口径；F2/F3/C2/GAP-10 标为已结清 |
| 2026-12-05 23:10 | **A6 达成（`fl55`）**：定位到 `fl53` ring-full 与 `fl54` 提交期 `ring timeout` 的共同根因——**CP 仍处于安全模式**（`RBBM_SECVID_TRUST_CNTL=0x1`）。落地 `zap/A650Zap.cpp`：SCM **PAS 13** 三连（`PAS_INIT_IMAGE` / `PAS_MEM_SETUP(0x8681a000,0x1000)` / `PAS_AUTH_AND_RESET`）加载 `a650_zap.elf`(13964 B)，再 `CP_SET_SECURE_MODE(0)`，`SECVID_TRUST_CNTL` 读回 `0x0`。实机：`backboardd`(slot 0)/`SpringBoard`(slot 1)/`WidgetRenderer_Default`(slot 2) 并发、18 次 `1600×2560` swap 全 `accepted=1`、0 崩溃 0 fault 0 timeout ⇒ **全彩桌面** |
| 2026-12-05 22:42 | **fl54**（`0be5c2e3`）：ring-full 风暴消失，`Submit` 成功进 CP，但 `RingTimeoutDiag`（`cb*_fsr` 为空、`rem` 未推）+ `CP poisoned` 锁存；`crashed=0`。归因指向 **CP 安全模式**（同轮 `StartEngine` 打 `zap: no backend, non-secure mode`） |
| 2026-12-05 22:18 | **fl53**（`ec11fe3b`）：同内核重打 payload 后出现 `RingEnqueue() ring full: wptr=226 rptr=240 need=26` + `Submit failed: Busy(retryable)` 风暴（`rptr` 已越过 `wptr`，环记账不自洽），未采用 |
| 2026-12-05 21:40 | **fl52**（`65215757`）：8 槽多客户端落地——`kMaxPluginClients=8`、`kMaxBo=1024`、`kTotalQueues=64`、`kL3Slots=768`，槽位 VA 划窗（slot 0 `0x80000000+512 MiB`，1..7 `0xA0000000..` 各 128 MiB），关闭前 `waitPendingWork`；同期 `BoImport`(16) 实现（`kParamsHostImport` + `dc civac` via `phystokv`）。8 槽全用上，`crashed` 仅 `AegirPoster` 1 次 |
| 2026-12-05 21:14 | **fl51**（镜像 `83c98757`）：恢复 `smp=1`（8 核）并去掉 `dagu-gpu-diag=1`；`backboardd` 与 `SpringBoard` 并发，但 `crashed` 5 次（`AegirPoster` 4 + `KaleidoscopePoster` 1）、`transfer` 停在 8 |
| 2026-12-05 20:59 | **fl50**（镜像 `71b53287`）：4 槽多客户端首版（`tb371fc` 对照）+ 热路径日志降噪；`backboardd(slot=0)` + `SpringBoard(slot=1)` 并发，0 崩溃 0 fault |
| 2026-12-05 20:51 | **fl49**：接入 `AppleKeyStoreState`（`offline-key-events=1 aks=1`）+ 沙箱白名单补 `SpringBoard/CollectionsPoster/PosterBoard`；`liveactivitiesd` 崩溃归零（0 vs 25）、实机跑满 `746 s` |
| 2026-12-05 04:33 | **A5（fl44）**：`OwnedCoherent → wb=1,share=3 (leaf=0xF47)`，首个真实 IB 4420 B/1105 dwords **207 µs** 消费完成、`WaitFence` 1 poll、`faults=0` |
| 2026-12-05 04:19 | **fl43（M3.7）**：`sRGB` + XR10→RGBA16F 前端 + iOS 17 `pipelineLibrary:` SPI，`crashed: backboardd=0`，首次客户端 `SubmitIbs` 到达 Adreno 650 |
| 2026-12-05 02:40 | fl38 二次真机证伪"偏好开关"路；定位拒绝点是 XR10 附件的 framebuffer fetch，改走显示色域 |
| 2026-12-04 22:25 | fl37 验证 G2 通过（0 内核错误）；`.ips` 定位 `QuartzCore` `'b3a8'` |
| 2026-12-04 21:45 | fl36 验证 G1 通过（`0x5000` 原样分配、127 次 `BoMap`、0 重叠） |
| 2026-12-04 | **SK-01..SK-05** 完成并逐项真机验证；架构审计 43 条差距入库 |
| 2026-12-03 夜 | floor 绕过（V0-b）+ `kL3Slots` 16→96；GPU↔UFS 四层解耦；ABI v2（20 方法）落地 |

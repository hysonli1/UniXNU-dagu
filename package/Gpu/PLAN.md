# GPU 主线计划与进度（Living）

> 这是**计划与进度**的唯一权威文档；架构、模块划分、调用链见 [`ARCHITECTURE.md`](ARCHITECTURE.md)。
> 规则：每次推进**就地修订**对应小节，并在 §7 变更记录留一行；**不要只在文末追加**。
> 时间基准：北京时间。最近更新：2026-12-05 19:45（**fl48 实机通过：根除 `uptime ≈ 80 s` UFS `TransferPoll.h` TOCTOU 假超时死机**，跑满 `215.6 s`、`store rd=10168 wr=1109 err=0/0/0`、`SubmitIbs` 218 µs、`DAGU-SWAP #4` 1600×2560 `status=0x0`、`0` panic/fault/clientDied；挂 Data 卷 stackshot 锁定 A6 灰屏真因：`SpringBoard` 主线程 `tid=264` 同步 XPC 阻塞于 `CHSChronoServicesConnection` → `chronod` → `liveactivitiesd` 无限 `SIGTRAP` 崩溃循环，且 `NativeSandboxGrantProcess` 尚缺 `SpringBoard`）。

---

## 0. 一句话现状

**GPU 内核侧已全通**（GMU 冷启动 → CP 自检 → SMMU → IOKit 发布 → ABI v2 → 插件连上），
**R1 / G1 已被 fl36 真机验证通过**：`0x5000` BO 按 4 KiB 粒度**原样分配**
（`:2261` `170.928 Alloc() alloc handle=0x200000001 pa=0xd7cf3000 bytes=0x5000`），
全轮 **127 次 `BoMap` 成功、0 次 `overlaps` 拒绝**（fl34 只走过 4 次），镜像跑满 **585 s** 无死机。

**内核驱动侧阻塞已清空（fl37 真机验证）**：`fl37` 跑满 **771 s**，`147` 次 `BoAlloc`、`143` 次 `BoMap`、`149` 次 `BoCpuMap` 全过，**`0` 次 `map refused`、`0` 次 `externalMethod` 报错、`0` 次 `not implemented yet`**（G1 与 G2 均验证通过）。`backboardd` 已成功建出 Metal 设备并进入 **`QuartzCore` 管线编译**。

**当前阻塞 = M3.7（`QuartzCore` 的 `'b3a8'` 帧缓冲，非 GPU 内核 bug）**：`.ips`（3 份 fl37 + 1 份 fl38）逐字一致地指向 `CA::OGL::MetalContext::create_pipeline_state`（`COREANIMATION` `SIGABRT`），拒绝点为 `luma_boost_lph` 在 **`Color(0)` 上的 framebuffer fetch**（`Metadata { entry: luma_boost_lph, arg: 5 } at Color(0)`），因为 `'b3a8' = RGB10A8_2P_XR10` 属扩展色域，而 `metal2vulkan` **对扩展色域附件的 fetch/blend 在任何设备上都不实现**（`fragment/color.rs:156`、`stage_io/extended_color.rs:86`）。

**已证伪的修法**：`CAEnableDeepFramebuffer=false` 写进 Data seed（fl38）**无效**——偏好不是控制色域的开关；`'b3a8'` 来自 OS profile 的 `/product/artwork-display-gamut = "P3"`。

**当前修法（fl40，`0100563f`，待刷）**：`fl39`（仅 `artwork-display-gamut = "sRGB"`）未刷即被取代——同 A650 + 同 21H461 的 `j716f` 时间线证明单靠 `sRGB` 仍撞同一 `Pb3a8Xm_TlubA2Xhf_Isrc / luma_boost_lph` 拒绝（`aeef1de` 已有 `sRGB`，4 天后 `f325804` 仍撞）。`fl40` 在保留 `sRGB` 的基础上**一次打包落地两层修复**：
1. **M3.7 用户态前端**（`patches/dagu-metal-frontend-ios17-xr10.patch` + `scripts/build-dagu-plugin-variant.py`，零改动 `UniXNU/`）：`XR10(550..555) → MTLPixelFormatRGBA16Float`、iOS 17 `pipelineLibrary:` SPI、`renderStderr=false`（防 `EXC_GUARD`）、`gFirstProblem[720]` + `GpuTraceProblem` 6 段；已重编 `/tmp/agx-gpuaddon-fl40.bin`（`b10cd217…`）与 `owner-trust.bundle`（`448aff4d…`）；
2. **M4 内核前置 P0/P1 清零**（避免跨过 M3.7 后在首个 `Submit` 立刻挂死）：① `A650Cp::HwInit` 补齐 13 段 A650 初始化（UBWC `RB/TPL1/SP_NC_MODE_CNTL`、12×`ADDR_MODE_CNTL`、UCHE、39 项 `CP_PROTECT`、SECVID TSB、GMU CX/PWR，继续跳过 `UCHE_GMEM_RANGE_MIN/MAX`）；② **GAP-10** 保留 `kParamsOwnedCoherent`（`floor.rs` 硬要求）并兑现 SMMU `LeafUnprivFor(wb,share)`（`0xE43` NC / `0xF47` WB-IS）+ 清除 `CB0.ACTLR.CPRE` + 删除 `root[0x1fe]` 调试踩写；③ **F2/F3/C2** BO Arena 两段式 `IOLock` + 全入口 `owner` 校验（含 `clientMemoryForType` 防枚举）+ `A650Smmu` 页表/TLBI 串行锁 + `gQueues`/原子 `gFenceSeq`；④ **Submit/Ring**：修复 `SubmitIbs` 每次清零 `memptrs.fence` 破坏单调性的 bug、加 `CP_RB_WPTR` GMU AHB fence 200 次重试、`CP_SCRATCH2` 写 seq 与 `ring_lock_`。seed 未变（`04913b3b…`）⇒ **不需 `Start over`**，直接 `Keep Data`。

关键订正（2026-12-04 晚，按时间顺序）：
1. fl34 的“backboardd 崩溃”定性当时不成立（主动关闭）；fl36 暴露 G2（按 pid 误杀 BO）；
2. **fl37 证明 G1/G2 均已彻底解决**：`backboardd` 的 `SIGABRT` 不再来自内核，而是 `.ips` 证实的 `QuartzCore` `'b3a8'` 管线翻译拒绝；
3. **fl38（`Start over` 后）证伪了“偏好开关”这条路**：plist 确实写对了（从 payload 抽 seed 验证），但崩溃 `.ips` 逐字不变 ⇒ 杠杆在**显示色域**（`artwork-display-gamut`），不在 `CAEnable*` 偏好。

| 项 | 状态 |
|---|---|
| 内核 bring-up | ✅ 已在真机验证（`fw_init=0x100` → GX → CP 自检 `0x5AFE1234` → fence → 发布） |
| ABI v2 / 隧道 / mailbox | ✅ 插件能连上并调用 `Query/GetDeviceInfo/SetPriority/BoAlloc/BoMap/BoCpuMap` |
| Metal 设备创建 | ✅ 已确认成功（fl36：长连接 `open#5` 走完 55 次调用，`BoAlloc/BoMap/BoCpuMap` 均成功） |
| 首个 `Submit` / A5 | ✅ **fl44/fl48 真机通过**：`backboardd` `pid=58` 真实 `SubmitIbs(4420B/1105 dwords)` 以 `0xF47` WB-IS 映射 **207–218 µs** 完成，`WaitFence` 1 poll 回信号、`GetStatus faults=0 suspends=0`、`DAGU-SWAP #4` 1600×2560 `status=0x0` |
| BO 4 KiB 粒度（G1） | ✅ **fl36 已验证**：`0x5000` 原样分配、127 次 `BoMap` 成功、0 次重叠拒绝 |
| 连接归属回收（G2） | ✅ **fl37/fl38 已验证**：fl38 为 `81 Alloc / 79 Map / 82 BoCpuMap`、**0 次内核方法错误** |
| 帧缓冲改 sRGB BGRA8（M3.7） | ✅ **fl43 真机通过**：`crashed: backboardd = 0`，苹果 logo 消失由 GPU 合成器接管（4 次 `1600×2560` swap） |
| 稳定性（`uptime ≈ 80 s` UFS 假超时） | ✅ **fl48 真机根除**：fl45 修 `is_debug_ptr_in_ext_paniclog` 抓出真 panic → fl46/fl47 `gFirstPoison`/`u2=0->0` 实锤 `TransferPoll.h` 抢占 TOCTOU → fl48 重查+5 s 超时跑满 `215.6 s`、`store err=0/0/0` |
| 崩溃可见性 | ✅ 已解决：`clientDied` vs `clientClose` + `logExitReason()`；BootLog v6 状态块 step 通道；`dagu_screenf` 关中断首入兜底 |

---

## 1. 目标与验收

**总目标**：让 iPadOS 的 Metal 应用在我们的 GPU 驱动上跑起来（先做到"能提交、能出帧"）。

**验收阶梯**（每级都要真机证据，不能只看日志推断）：

| 级别 | 判据 | 现状 |
|---|---|---|
| A1 | 内核侧 GPU 上电 + CP 自检通过 | ✅ |
| A2 | IOKit 发布 + 插件连上（`matching IOAcceleratorES -> 1`） | ✅ |
| A3 | Metal 设备创建成功且**进程不崩** | ✅ **fl43 真机通过**：`crashed: backboardd = 0`，跨过 `'b3a8'`/`luma_boost_lph` 管线编译 |
| A4 | 出现首次 `CreateQueue`/`Submit`（我方日志可见） | ✅ **fl43 真机通过**：`backboardd` 发起首次真实 `SubmitIbs(0x70c36000, 4420B, 1105 dwords)` |
| A5 | CP 消费提交、fence 回信号、无 fault | ✅ **fl44 真机通过**：`153.821 s` `SubmitIbs(0x70a36000, 4420B/1105 dwords)` → **207 µs** `RingKick consumed (rptr=58 polls=2)` → `WaitFence fence 2 seen after 1 polls` → `GetStatus faults=0 suspends=0` |
| A6 | 屏幕出第一帧（`SpringBoard` 桌面/锁屏 UI） | 🚧 **非 GPU 问题**：fl48 `backboardd` 零崩溃且完成 4 次全屏 `DAGU-SWAP`；Data 卷 stackshot（`160645..160841`）实锤 `SpringBoard` 主线程卡在 `CHSChronoServicesConnection` → `chronod` → `liveactivitiesd` 无限 `SIGTRAP`（`SessionSyncEngine+0x1d4f8`），且 `NativeSandboxGrantProcess` 尚缺 `SpringBoard` |

---

## 2. 里程碑路线（M0 起）

| 里程碑 | 内容 | 状态 | 对应镜像 |
|---|---|---|---|
| M0 | 骨架拆分（SK-01..SK-05）+ 架构收敛 | ✅ | sk01..sk05 |
| M1 | fill 第一批（GAP-01/02/04/07/17 等 5 补丁） | ✅ | fl01 |
| M2 | 日志/取证基础设施（可见性、心跳、解码器、**v6 持久日志**） | ✅ | fl03 起 → fl07 |
| M3 | Metal 设备创建后不崩 | ✅ 达成（设备建出、进程健康） | fl30 → fl34 |
| **M3.5** | **R1 / G1：修复 BO 4 KiB 粒度圆整 bug，让 `BoMap` 通过** | ✅ **fl36 已验证**（`0x5000` 原样分配、127 次 `BoMap`、0 次重叠、585 s 无死机） | fl34 定因 → fl36 |
| M3.6 | G2：BO 归属/回收改按连接实例 `this`，消除内核误杀 BO | ✅ **fl37 已验证**（`147 Alloc / 143 Map / 149 CpuMap`，0 内核错误，771 s 无死机） | fl36 定因 → fl37 |
| **M3.7** | **绕过 QuartzCore `'b3a8'` XR10 管线拒绝** | ✅ **fl43 已验证**（`artwork-display-gamut=sRGB` + XR10→RGBA16F 前端补丁，`crashed: backboardd=0`） | fl43 |
| **M4** | **首个真实客户端 `Submit` 到达 Adreno 650 并无错完成（A5）** | ✅ **fl44/fl48 已验证**（`0xF47` WB-IS + 207–218 µs 完成 + 0 fault；fl48 同步根除 UFS 80 s 假超时） | fl44 → fl48 |
| M5 | 提交/内存路径完整（异步 Submit、cache 维护、每客户端 VM） | ⏳ | — |
| M6 | 真中断（GIC SPI 300）+ 无轮询 | ⏳ | — |
| M7 | 出帧 + 稳定性（DCVS/DDR 投票、诊断加固） | ⏳ | — |

---

## 3. 当前节点（M3.7：QuartzCore `'b3a8'` 扩展格式偏好修复）详述

> 本节以 **`fl37`** 真机（[msgbuf.txt](../../gen/bootlog/boot-fl37-20261204-2155/untagged-195745/msgbuf.txt)，771 s）
> 及同步挂载 Data 卷抓到的 3 份 **`backboardd-*.ips` 真实崩溃报告**为准。

### 3.1 fl37 实测：G2 已生效，内核驱动零错误

- `state=2(round-committed)`、`uptime=707 s`（msgbuf 末行 `771.6 s`）、`panic_attempts=0`、`write_errors=0`；
- 全轮 **`147` 次 `BoAlloc`、`143` 次 `BoMap`、`149` 次 `BoCpuMap`**；
- **`map refused = 0`、`externalMethod 0 (Unknown) -> = 0`、`not implemented yet = 0`**；
- 短连接 `open#6/#7/#8` 关闭后 `open#5` 不再丢失 BO，每次 `backboardd` 都在 `BoCpuMap` 之后正常存活 ~500–800 ms 并进入用户态渲染管线构建。

### 3.2 ★ 决定性证据：3 份 `backboardd-*.ips` 实锤崩溃点

挂载 `/Volumes/dagu-data/mobile/Library/Logs/CrashReporter/` 后，首次拿到 `backboardd` 自身生成的 `bug_type 309` 报告（`backboardd-1969-12-31-161030.00018.ips`、`160750.00016.ips`、`160741.00011.ips`），三份终止原因**完全一致**：

```text
termination: { namespace: "COREANIMATION", code: 4, signal: "SIGABRT" }
details:
  spec=Pb3a8Xm_TlubA2Xhf_Isrc
  render pipeline: Translation {
    error: Unsupported(Unsupported {
      feature: Format, needs: NotImplemented,
      location: Some(Metadata { entry: Some("luma_boost_lph"), arg: Some(5), key: None } at Color(0))
    }),
    functions: ["std_vert1_lph", "luma_boost_lph"]
  }
faultingThread: QuartzCore CA::OGL::MetalContext::create_pipeline_state -> abort_with_payload
```

**根因链（全部代码+数据实证）**：
1. `Pb3a8` = Apple 10-bit 双平面扩展色域帧缓冲 `'b3a8'`（`RGB10A8_2P_XR10`），`metal2vulkan` 明确拒绝其混合/fetch（`extended_color.rs:86`、`color.rs:156`）；
2. 官方文档已给出标准约束：`UniXNU/docs/zh/devices/e5.md:433`（`Use backboardd CAEnableDeepFramebuffer=false for this SDR panel`）与 `amethyst-bluedmc-amethyst.md:375`；
3. 检查 Data 卷 `/Volumes/dagu-data/mobile/Library/Preferences/` 发现：
   - `com.apple.backboardd.plist` 里只有 `NativeAdrenoMetalPlugin.mm:691-692` 写入的 `CAEnableFramebufferCompression=False` 和 `CAEnableIOSurfaceCompression=False`，**没有 `CAEnableDeepFramebuffer`**；
   - `backboardd.plist` 则是 143 字节全 0 且从未被 `backboardd` 读取；
4. 追溯来源：`UniXNU-dagu/scripts/seed-data-dagu-prefs.py:39` 错写了 `EXTRA_FILE = 'backboardd'`（官方 `seed-data-skip-setup.py` 所有域均带 `com.apple.` 前缀）。

### 3.3 fl38 二次真机（`Start over` 后）：偏好路无效，暴的是色域

`fl38` 在 `Install and boot → Start over (data-reset)` 下完整开机（`gen/bootlog/boot-fl38-20261204-2220/untagged-222117/msgbuf.txt`，`state=2`、`uptime 245 s`、`panic_attempts=0`）：

| 指标 | 值 | 含义 |
|---|---|---|
| `the persistent store holds no Data` / `device is not ready` | **0 / 0** | store 已按新 seed 重建，`data-reset` 生效 |
| `OPEN pid=` / `CLOSE how=` | 204 / 198 | 客户端连接正常 |
| `Alloc()` / `Map()` / `map refused` | 81 / 79 / **0** | G1/G2 仍然健康 |
| `BoCpuMap` | 82 | 全部成功 |
| `externalMethod 0 (Unknown) ->` / `not implemented yet` | 0 / 0 | 内核零方法错误 |
| `SubmitIbs` / `ib[0] iova` | 1 / 1（`82.5 s` 启动自检） | 客户端**仍然 0 次** `Submit` |
| `crashed: backboardd` / `xstat=0x6` | **6 / 6**（206/227/238/247/256/268 s） | 仍崩 |

同步挂载 Data 卷后拿到本轮新 `.ips`：**`backboardd-1969-12-31-160434.00011.ips`**（`bug_type 309`）——终止原因与 fl37 **逐字相同**：`termination.namespace=COREANIMATION code=4 signal=SIGABRT`，`spec=Pb3a8Xm_TlubA2Xhf_Isrc`，`luma_boost_lph` 在 `Color(0)` 上 `Unsupported(Format, NotImplemented)`，faulting frame 仍是 `QuartzCore CA::OGL::MetalContext::create_pipeline_state` → `abort_with_payload`。

**结论：`CAEnableDeepFramebuffer=false`（Data seed）不是控制 `'b3a8'` 的开关。** seed 本身已确认写入正确：从 `fl38` 的 `payload.img` 抽出 `scratch-data.img`（`sha256 04913b3b…`，与 `payload.json:data_ramdisk_sha256` 一致）后挂载，`com.apple.backboardd.plist` **确实**含三键且均为 `False`。

> ⚠ 读盘陷阱：`dagu-data-mount.py` 重建出来的卷里，**seed 自带但运行期未重写的文件会显示为全 0**（同卷的 `com.apple.purplebuddy.plist`、`com.apple.migration.plist` 也是全 0）。⇒ **不能用这个挂载视图验证 seed 文件内容**，必须从 `.dbr`/`payload.img` 里抽。

### 3.4 真正判据：拒绝点是 **XR10 附件上的 framebuffer fetch**，所以必须把帧缓冲换成 8-bit

`.ips` 的 `location` 是 `Metadata { entry: luma_boost_lph, arg: 5 } at Color(0)`——即拒绝被“定位”到 `luma_boost_lph` 的**某个参数**并系到 `Color(0)`，而不是管线描述符本身；对应 `select_param()` 里“把 color 附件当输入取色（framebuffer fetch）”的拒绝分支：`crates/metal2vulkan/src/lower/fragment/color.rs:156`（`codes_round_the_tile`）与 `lower/stage_io/extended_color.rs:86`。文档也写明：`BGR10_XR/BGRA10_XR/RGB10A8_2P_XR10` 及其 `_sRGB` 双子的 **fetch 与 blend 在任何设备上都不实现**（`docs/API.md:2857` 附近、`extended_color.rs:25-40`）。

⇒ 只要 CoreAnimation 的帧缓冲是 `'b3a8'`，带 framebuffer fetch 的管线（`luma_boost_lph` 就是）就会持续失败，**换偏好不如换帧缓冲颜色空间**。

### 3.5 修复方向与 fl39

**直接杠杆是显示色域而非偏好**：OS profile 把 `/product/artwork-display-gamut` 定为 `"P3"`（`profiles/os/ipados-17.7.11-21H461/profile.toml:79`），板级未覆盖 ⇒ 宽色域 ⇒ QuartzCore 选 10-bit 双平面 `'b3a8'`。

同 GPU（A650）、同 OS train（21H461）已有先例：`gts7xlwifi`（SM-T733）记录为 **`ADT artwork-display-gamut = sRGB; 12 text_fixups (SM-T733 21H461 sRGB/BGRA8 policy)`**，并写明 “CoreAnimation XR10/b3a8 composition striped on A650 … **forcing sRGB BGRA8 (text_fixups + gamut) removed the stripes**”（`UniXNU/docs/.vitepress/device-records/gts7xlwifi.toml:95,97`）；另有 5 块 `sheng-*` 板把 `artwork-display-gamut = sRGB` 作为常态配置。

**本轮落地（fl39）**：`UniXNU-dagu/board.toml` 新增板级覆盖

```toml
["adt"."product"."string"]
"artwork-display-gamut" = "sRGB"
```

（TOML 表路径必须写成 `["adt"."product"."string"]` 的三段引号形式；写成 `["adt.product"."string"]` 会被解析成一个名为 `adt.product` 的单键，静默无效——本轮已踩并纠正。）

已实测校验：从 `fl39` 的 `payload.img` 抽出 `kernel.macho.adt`，`artwork-display-gamut` 的值为 `sRGB`（`P3` 出现次数 0）。

> seed 未变（`data_ramdisk_sha256` 仍为 `04913b3b…`）⇒ **fl39 不需要再 `Start over`**，直接 `Keep Data` 启动即可生效。

判据：`backboardd` 不再出现 `Pb3a8Xm_TlubA2Xhf_Isrc` / `luma_boost_lph` 的 `SIGABRT`，`QuartzCore` 管线编译通过并推进到 `CreateQueue` / 首次 `Submit`。若连 `text_fixups` 那一半也需要，再按 `gts7xlwifi` 的 12 处 QuartzCore 26 位/8 位策略补 `[payload] text_fixups`。

### 3.6 已排除的假设

| 假设 | 排除依据 |
|---|---|
| fl34 的“backboardd 崩溃” | 当轮 `logExitReason()`：`stat=2(SRUN) xstat=0` ⇒ 主动关闭；fl36 才是真 `SIGABRT`（§3.2），两轮定性不同，不能混用 |
| fl36 的 `SIGABRT` 是客户端自身缺陷 | 崩溃前**一定**先出现 `ReleaseAllFor` + 随后 `BoMap/BoCpuMap` `BadArgument`/`unknown handle`，且被 Free 的 handle 属于**另一条仍存活**的连接 ⇒ 我们误杀 |
| `SIGABRT` 是 BO 粒度/重叠残留 | fl36 全轮 127 次 `BoMap`、0 次 `overlaps`；`0x5000` 按原样分配（§3.1） |
| floor（runtime contract）拒绝 | 补丁后 `REQUIRED` 66 项在 A650 **全部为真**；`GetTimestamp` 两次递增成功 |
| ABI 结构不一致 | `turnip-abi` 报告：28 对同名结构体逐字段比对 **0 处差异**；方法号 1..20 一致；两侧 `static_assert` 全同 |
| 重叠是“合法 suballoc，应当放行” | fl34：`same_pages=0`，两笔 BO 物理页不同；且 `Free()` 按整笔 BO `Unmap`，放行会清掉别人的页（C6' 永远拒绝） |
| `BoMap` 拒绝码选错（本该给 Busy 让它重试） | `tu_knl_darwin.cc:1185-1186` **不在任何重试环里**，`Busy` 与 `BadArgument` 对 BoMap 完全等价 |
| 日志抓不到 / msgbuf 太小 | 解码器已修；`msgbuf=1 MiB`；v6 双槽 + 状态块；停机出口落盘钩子已在 fl36 生效（585 s 完整窗口） |
| `mediaserverd` 沙箱拒绝是主因 | `deny(1) iokit-open-user-client` 确实存在（pid 29），但 backboardd 的连接**全部打开成功**；沙箱是连不上 GPU 的独立问题（SB1） |

### 3.7 下一步行动项（按优先级）

| # | 行动 | 判据 | 状态 |
|---|---|---|---|
| M3.7-1 | 修复 `seed-data-dagu-prefs.py` 写入 `com.apple.backboardd.plist`（含 `CAEnableDeepFramebuffer=False`） | 不再出现 `Pb3a8Xm_TlubA2Xhf_Isrc` / `luma_boost_lph` 崩溃 | ✅ seed 已重包、**待 fl38** |
| G2-1 | BO 归属/回收从 `pid` 改为**连接实例 `this`** | fl37：147 `BoAlloc` / 143 `BoMap` / 149 `BoCpuMap` 0 错 | ✅ **fl37 已验证** |
| G2-2 | （仅当 fl37 仍有跨连接失效）按连接分 arena / 每进程页表 | 连接间零共享资源 | ⏸️ 备选 |
| R1-1 | 内核 `A650BoArena` 4 KiB 粒度 + 拒绝非 4K 对齐 + 失败打 `req_bytes` | `0x5000` 不再被圆成 `0x8000`、无 `overlap=0x3000` | ✅ **fl36 已验证**（§3.1） |
| R1-2 | `BoFree` 的 `Result::Busy → kIOReturnBusy` | 不再出现 `vk_device_set_lost("deferred BoFree failed")` | ✅ fl34 已修 |
| R1-3 | 重叠检查撤回“同页放行”，日志打全 `overlap=/same_pages=` | 日志出现 `overlap=0x3000, same_pages=0` | ✅ fl34 已验证 |
| R1-4 | 清理调试开关（`dagu-gpu-trace` 等默认关） | 我们自己的日志不再占大头、启动时序稳定 | ✅ fl33 已做 |
| M4-1 | 解决 `GAP-10` cache 一致性（`OwnedCoherent` 与 SMMU/D-cache 语义对齐） | 首个 `Submit` 的 IB 内容对 CP 可见，不读到零/挂死 | ⏳ **G2 之后的下一个拦截点** |
| R1-5 | `mediaserverd` 的沙箱拒绝（MACF 不许 `iokit-open-user-client`） | `Sandbox` 行消失、pid 29 能建连接 | ⏳ 待做（GPU 之外的独立问题） |

### 3.8 M4 前置风险预警（`GAP-10`，不随 M3.7 消失）

- `BoMap`/`BoCpuMap` 通了之后，客户端会立刻向 `CreateQueue` / `Submit` 推进；
- 但当前 `service/A650Publish.cpp:558` 宣告 `kParamsOwnedCoherent`（Turnip 据此在 `BoCpuMap` 选
  `kIOMapCopybackCache`，写命令流后**不刷 D-cache**），而 `service/A650BoArena.cpp:463` 忽略
  `writeback/shareability`、SMMU 仍映射成 Non-Cacheable（`0xE43`），`submit/A650Submit.cpp:210` 也只做了 `dsb sy`；
- **后果**：首次 `Submit` 时 GPU 可能从主存读到未刷出的零或旧内容（官方 `NativeAdrenoUserClient.cpp:255`
  记录的 `int-147` 同型）；
- ⇒ G2 一过就轮到它：关闭 `OwnedCoherent` 改回 WriteCombine，或补全 SMMU WB-IS / 提交前 D-cache clean。

## 4. 未完成缺陷清单（按严重度）

| 编号 | 严重度 | 内容 | 状态 |
|---|---|---|---|
| F2 | P0 | handle/token 无归属校验，token = slot+1 可枚举 ⇒ 跨连接可操作别人的 BO | ⏳ 未修 |
| F3 | P0 | arena/页表零锁；XNU 对同一连接只给读锁 ⇒ 同连接可并发双释放（重复 `Map` 两次成功就是并发指纹） | ⏳ 未修 |
| C2 | P0 | `Alloc` 扫空槽与写槽之间无锁 ⇒ 泄漏 + 返回的 handle 立即失效 | ⏳ 未修 |
| GAP-10 | P1 | 宣告 `OwnedCoherent` 但未做 cache 维护（提交前 clean / invalidate） | ⏳ 未修 |
| GAP-03 | P1 | `Submit` 仍同步实现，缺异步/超时路径 | ⏳ 未修 |
| GIC | P1 | 中断仍轮询；内核已提供 `armcpu_spi_attach`，SPI 300 ⇒ INTID 332 | ⏳ 未接 |
| VM | P1 | 仍是全局单一 VM/arena，缺每客户端地址空间 | ⏳ 未做 |
| PWR | P2 | DCVS / DDR 投票未实现 | ⏳ 未做 |
| INFO | P2 | `gmem_base = 0`（Turnip 会消费该字段） | ❓ 待查 |

已修并验证：F1（UAF）、C1（descriptor 长度 0）、C3（回滚范围）、C4（`ReapOrphans` 接线）、C6（iova 重叠拒绝）、GAP-07（BO 归属回收）、GAP-09（分片分配）、G1（BO 4 KiB 粒度，fl36 真机验证）。

**2026-12-04 晚新增/订正**：

| 编号 | 严重度 | 内容 | 状态 |
|---|---|---|---|
| C6' | — | C6 曾被改成"同页重叠放行"（fl30），**已撤回**：`same_pages=0` 证明物理页不同；且 `Free` 按整笔 BO `Unmap` 会清掉别人的页 | ✅ fl34 撤回 |
| E1 | P0（已修） | `A650BoArena::Free` 的延迟释放返回 `Result::Busy`，却被映射成 `kIOReturnBadArgument` ⇒ Turnip `:754` 走 `vk_device_set_lost("deferred BoFree failed")`，把一次**正常的延迟释放**升级成设备丢失。改为 `kIOReturnBusy`（Turnip 唯一的重试码，`:752-753`） | ✅ fl34 |
| G1 | P0（已修并验证） | `A650BoArena.cpp` 旧 `kAllocAlign=0x4000` 把 4 KiB 粒度的 `0x5000` BO 静默圆整为 `0x8000` ⇒ 与 Turnip VA 树差 `0x3000` 并触发 `BoMap` 重叠拒绝（R1 真因）。改为 4 KiB 粒度 `ValidateAlloc`（拒绝非 4K 对齐、不圆整），物理对齐按 `1<<align_log2` 推导 | ✅ **fl36 已验证**：`0x5000` 原样分配、127 次 `BoMap`、0 次重叠 |
| G2 | P0（已修并验证） | BO 归属/回收按 **pid** ⇒ 同进程短探针连接关闭误杀长连接 BO ⇒ `BoCpuMap/BoMap` `BadArgument`。修复：改按**连接实例 `this`**，`ReleaseAllFor(nullptr)` 保护内核缓冲 | ✅ **fl37 已验证**（143 `BoMap` / 149 `BoCpuMap` 0 错） |
| M3.7 | P0（已修，待 fl38） | `scripts/seed-data-dagu-prefs.py:39` 错写 `EXTRA_FILE = 'backboardd'` 导致 `com.apple.backboardd.plist` 缺 `CAEnableDeepFramebuffer=False` ⇒ `QuartzCore` 走 `'b3a8'`（`Pb3a8Xm_TlubA2Xhf_Isrc`）被 `metal2vulkan` 拒绝并 `SIGABRT` | 🚧 已修并打包 **fl38**（待刷） |
| SB1 | P1 | `mediaserverd`(pid 29) 打开我们的 user client 被 **Sandbox/MACF 拒绝**（`deny(1) iokit-open-user-client AGXDeviceUserClient`）⇒ 只有 backboardd 能用 GPU，媒体/视频路径将来必然撞墙 | ⏳ 待修 |
| DBG1 | P1 | 调试开关清理：`dagu-gpu-trace`（逐 selector 日志）默认关；逐调用同步落盘已移除（它会改变启动时序，制造"忽死忽活"假象） | ✅ fl33 |

---

## 5. 证据与工具（随时可用）

### 5.1 构建与发布

```bash
GPU_ADDON=<addon.bin> GPU_EXTRA_CDHASH=<hash> CLANG_BIN=/opt/local/libexec/llvm-20/bin \
  bash _work/tools/build/build-all.sh kernel-boot
# 产物发布到 ../gen/img/boot-<tag>-<日期时间>.img + sha256；提交用 git commit --amend
```

### 5.2 镜像谱系（每个都要记 sha256）

| 镜像 | 目的 | sha256 |
|---|---|---|
| fl01 | hwcg + DeviceInfo | 1f243d49 |
| fl02 | BO 归属/回收前夜 | 145a4828 |
| fl03 | 日志节流 + 完整窗口 | 9cd034ea |
| fl04 | GAP-07 回收 | ee4e2d27 |
| fl05 | F1 UAF 修复 + 心跳 | f3f097b0 |
| fl06 | GAP-09 分片分配 | 2b65cd3a |
| fl07 | C1/C3/C4/C6 + CrashDump + BootLog v6 首版 | **启动即崩**（v6 在 `NativeUfs::startRoot` 同步路径里读盘） |
| fl08 | v6 的读移出启动路径（延迟加载 + `canRead` 门控） | **仍启动即崩**（UFS 段） |
| fl09 | 回退到 v5 writer（只写不读），CrashDump 移出归档 | 备用（已知可开机路径） |
| fl10 | v6 + 缓冲区根因修复（读 4 KiB 缓冲、写 4 KiB 暂存） | **已真机跑通**，暴露"首轮账目"缺陷 |
| fl11 | fl10 + **写入器账目修复**（失败不丢数据、首轮强制 ring 偏移 0、首轮诊断行） | 已刷 |
| fl12 | fl13 前身：可控死机探针（已废弃，改用 DebugUtil） | 已废弃 |
| fl13 | GPU 注册移到 UFS 之后 + panic_mark 探针 | 已刷，验证 panic 可落盘 |
| fl16 | 裸 panic（panic_now 无预 flush） | 已刷，**state=6 + 10 帧回溯** |
| fl18 | 删除调试 panic 代码 + clientClose/clientDied 记录退出原因 | 5aab7529 |
| fl19 | 逐 selector 日志 + `inner=` 解析 | ae0fa4b5 |
| fl20 | writer 诊断行 | 2fc4ca82 |
| fl21 | 首轮跳过前置零洞（`log_setsize` 旋转） | 92802bfd |
| fl22 | 日志落盘点修正 | 030b1101 |
| fl23 | **状态块 step 通道**（write-ahead intent） | a9f79a20 |
| fl24/fl25 | 危险探针用 boot arg 门控（默认关） | 58f3c4bb |
| fl26 | `SubmitManifest` 实现 | 98c41ea3 |
| fl27 | open type 过滤（**只放行 0x4147 —— 后来证明是错的**） | d63c56c1 |
| fl28 | 错误码映射（Timeout/Busy → Busy） | 090be95a |
| fl29 | **延迟释放先归还 iova**（`free deferred … released iova=`） | 04beb540 |
| fl30 | 重叠改"同页放行"（**已撤回**） | 117d3fef |
| fl31 | 存储路径失败留痕 + 心跳带 store 遥测（证明存储只是陪葬） | b1e8862d |
| fl32 | open type 改按**家族前缀**放行（修 fl27 的 118 次误拒） | 705e80b7 |
| fl33 | 撤回调试开关（`dagu-log-sync` / 逐 selector 日志 / 100 ms 周期） | 094fc948 |
| fl34 | 撤回同页放行 + `BoFree Busy → kIOReturnBusy`；**真机：163 s 未复位，暴露 `0x5000→0x8000` 圆整现象** | b39d6cea |
| fl35 | BO 4 KiB 粒度修复（`ValidateAlloc` + `1<<align_log2` 物理对齐 + `BoAlloc` 失败日志）；已刷：**卡在 `OPEN #5`**（屏末 `NNNNMACH Reboot` + `MakeUserClient`，日志缺末 ~8 行，见 §5.3/§7） | fa54f5bf |
| fl36 | fl35 + `dagu-panic-logging.patch` 补全停机/非 panic 调试出口落盘（`DebuggerWithContext` + `halt_all_cpus`）；**已刷并判读**：`585.6 s` 完整窗口无死机、**G1 验证通过**（`0x5000` 原样分配、127 次 `BoMap`、0 次重叠），同时暴露 **G2**（`ReleaseAllFor(pid)` 跨连接误杀 ⇒ `backboardd` `SIGABRT`） | 2af395df |
| fl37 | fl36 + **G2 修复**（BO 归属/回收改按连接实例 `this`）；**已刷并判读**：`771 s`、`147 BoAlloc / 143 BoMap / 149 BoCpuMap` **零内核错误**；`.ips` 定位 `QuartzCore` `'b3a8'` 崩溃 | a5b12d21 |
| fl38 | fl37 + 修复 `scripts/seed-data-dagu-prefs.py`（`com.apple.backboardd.plist` 置三键 False）；**已刷两次**：①未 `Start over` ⇒ store `Kept`、`disk2: device is not ready.`；②`Start over` 后完整开机但 **`.ips` 逐字不变**（仍 `Pb3a8Xm_TlubA2Xhf_Isrc`）⇒ 偏好路证伪 | 193f8c4b |
| fl39 | fl38 + `board.toml ["adt"."product"."string"] artwork-display-gamut = "sRGB"`（未刷即由 fl40 取代：`j716f` 证明单靠 `sRGB` 仍撞 `Pb3a8/luma_boost_lph`） | fb2214be |
| fl40 | M3.7 + M4 前置一体化包；**已刷**：`A650SmmuPageTable::Alloc()` 的 `#ifdef DAGU_GPU_KERNEL` 分支漏调 `AllocTable` 建池且把 `pool_used_` 刷满，导致 `StartGmu` 首次 `smmu map iova=0x4000 -> MemoryFailed`，GPU 未发布（纯软件渲染开机 197 s、4 次 `BGRA` swap、0 panic） | 0100563f |
| fl41 | fl40 + 修复 `A650SmmuPageTable::Alloc()`；**已刷验证**：SMMU 池化、`CB0 ACTLR 0x3->0x1` 清 CPRE、GMU 冷启动、13 段 `HwInit`（`sp_nc=0x26`）全部实机通过；停在 `SubmitMeInit()` 调 `RingEnqueue()` 误判 `!ready_` 返回 `Argument` | f86f073f |
| fl42 | fl41 + 修 `RingEnqueue`；**已刷验证**：**整套 M4 新内核 100% 实机通过**（`CP ready`、`CP_MEM_WRITE 0x5afe1234`、`self-test fence cleared`、`IOKit submit path all Ok`、`StartEngine done: Ok`、0 故障）；但插件打出 `PUB no device: no bundled Vulkan device meets the runtime [floor]` —— 查出 `build-dagu-plugin-variant.py` 的 bridge 跳过钩子未兼容 `PosixPath`，把 floor-patched bridge 覆写成了框架原版 | 04431134 |
| **fl43** | fl42 同内核 + 修复 `build-dagu-plugin-variant.py`（bridge 钩子兼容 `PosixPath` + 启动前强校验 `.a.json` 含 `dagu-metal2vulkan-floor-a6xx.patch`）并重编**双补丁插件**（floor bridge `a4dc599e…` + XR10 前端 `0e623a5d…` → `/tmp/agx-gpuaddon-fl43.bin`）；seed 未变免 `Start over` | **eb746092** |

### 5.3 日志（真机）

- 持久窗口：`package/BootLog.cpp`，`first_lba=30641920`、`window_blocks=8192`；
- 导出后解码（**必须用新解码器**，它会解出块尾残留的"上一次启动"日志）：
  ```bash
  python3 _work/tools/forensics/bootlog-tools/decode-window.py --decode <log.bin> --out /tmp/salvage
  ```
- 心跳：boot arg `dagu-watch=1` ⇒ 每 5 s 一行 `[dagu] beat t=… rounds=… store: rd=… wr=… err=读/写/参数 max=…us`，用于区分"安静"与"挂死"，并顺带监视存储健康。
- **状态块 step 通道**（硬复位后唯一可读）：`state.txt` 的 `step_seq / step_id / step_kind / step_code / step_arg`。
  判据：`panic_attempts==0` + 屏幕像 panic ⇒ **硬复位**（不是 `panic()`），只能靠 step 通道看"最后一步"。
- **停机/非 panic 调试出口的落盘钩子**（`patches/xnu/dagu-panic-logging.patch`，三条出口全在 `osfmk/kern/debug.c`）：`panic_trap_to_debugger()`（panic，phase 2）、`DebuggerWithContext()`（非 panic 的 `Debugger()`，phase 2）、`dagu_halt_flush()`（phase 4）。`osfmk/arm64/machine_routines.c:801` 的 `halt_all_cpus()` 在打印 `MACH Reboot` / `CPU halted` **之后**、`PEHaltRestart()` 之前调用它，所以屏幕上那两行此刻一定已在 `msgbuf` 里；`boot_log_panic_flush_text(phase)` 单调递增、后写覆盖先写；正常路径零开销（`weak_import` 空引用直接跳过）。
- 判据：**屏幕打出 `MACH Reboot` 但日志窗里没有它** ⇒ 落盘钩子没跑到（或走了硬复位）。补钩子后日志尾部会出现 `[dagu] halt_all_cpus reboot=… caller=0x…` 加一段回溯，`caller` 可在 `kernel.macho` 里直接反查是谁触发（`host_reboot` / `reboot_kernel` / `kdp_machine_reboot_type`）。
- **userspace（iOS 自身）日志** — `db/diagnostics/**` 的 tracev3 v7：
  ```bash
  ~/Desktop/work/unixnu/tools/read-ios-logs.sh --grep boot-args      # 需要 /Volumes/dagu-data 已挂载
  ~/Desktop/work/unixnu/tools/read-ios-logs.sh --uuid BDBD4820…      # 按 library/dylib UUID 过滤
  ```
  底层是 Mandiant `macos-UnifiedLogs` 的 `unifiedlog_iterator`，必须 `--mode log-archive` 且把 `db/uuidtext`（211 MB）一起链进视图，否则消息体解不出。
  **已确认的事实**：插件 `BDBD4820…` 与 turnip `9563E0FF…` 在全部 104 个 tracev3 里**原始字节命中 0 次** ⇒ 我们的插件**从未输出过 os_log**。想让客户端"说话"，必须让插件自己写（设备补丁）。

### 5.4 Data 卷取证（**24 秒**，不要裸扫 32 GiB）

```bash
python3 ~/Desktop/work/unixnu/tools/dagu-data-mount.py   # 拉取 store 脏页并重建挂载到 /Volumes/dagu-data
# 卸载：python3 ~/Desktop/work/unixnu/tools/dagu-data-mount.py --unmount
```

崩溃报告：`/Volumes/dagu-data/mobile/Library/Logs/CrashReporter/*.ips`
符号化：`ipsw dyld a2s <dyld_shared_cache_arm64> <addr>`（SystemCryptex 卷内的 `com.apple.dyld`）。

---

## 6. 工作约定（硬性）

1. **证据优先**：任何结论要么带 `文件:行`，要么写"未确认"；**禁止"可能是/应该是"**；
2. **不猜就摇人**：有疑问先派专家做专题分析（取证 / 审计 / 机制研究），拿证据再改代码；
3. **单线构建**：不同时跑两个 `build-all.sh`（会抢 `out/`）；
4. **每步三验**：host PASS → 内核 `BUILD=0` → 真机日志判读；
5. **文档同步**：结构改动当步更新 `ARCHITECTURE.md`（架构）+ 本文件 §7（进度）；
6. **版本管理**：`git commit --amend` 在基线 commit 上推进，`git add` 只加具体源文件。

---

## 7. 变更记录

| 日期 | 事件 |
|---|---|
| 2026-12-05 19:45 | **fl45→fl48 根除 `uptime ≈ 80 s` UFS 假超时死机 + Data 卷 stackshot 锁定 A6 灰屏真因**。① **fl45**（`0e191bdd…`）修复 `is_debug_ptr_in_ext_paniclog()` 空指针 Data Abort 并加 `dagu_screenf` 兜底，首次抓出此前被吞成 `pNNNNMACH Reboot` 的真实 panic：`UFS ROOT FAILURE: root window read failed`；② **fl46**（`323ddf13…`）加 `gFirstPoison` CAS 锁存 + 关中断防抢占刷屏，抓到 `where=3 slot=1 res=e00002d6 ocs=0f polls=51 db=00000001`；③ **fl47**（`e6b9b4f2…`）退回 Region A 行隔离并加 `u2=<inv前>-><inv后>`，在 `backboardd` 6 MiB `token=4` 紧后抓到 **`u2=0->0` + `db=0` + `ocs=0f`**，100% 实锤为 `TransferPoll.h` 在 `doorbell()==1` 与 `expired()==true` 之间被 `smp=0` 抢占 >1 s 造成的 TOCTOU 假超时；④ **fl48**（`ff6e1f88…`）在 `TransferPoll.h` `expired()` 后补一次 `doorbell/OCS` 重查（`TransferPoll.cpp` 补单测 PASS）并将读写超时放宽至 5 s，实机跑满 `215.6 s`、`store rd=10168 wr=1109 err=0/0/0`、`SubmitIbs` 218 µs、`DAGU-SWAP #4` 1600×2560 `status=0x0`、`0` panic/fault；⑤ 挂 `/Volumes/dagu-data` 核查 100 份 stackshot，实锤 A6 灰屏非 GPU 问题：`backboardd` 全线程健康空闲，但 `SpringBoard`（PID 27 `tid=264`）在 `lsd`/`containermanagerd` 跑完后连续 12 份快照（116 s）永久卡死在 `CHSChronoServicesConnection` → `chronod`（`ActivityKit.frequentUpdatesObservationClient`）→ `liveactivitiesd` 无限 `SIGTRAP` 崩溃循环（25 份 `.ips` 均崩在 `SessionSyncEngine+0x1d4f8`）；另对照 `gts7xlwifi.toml:127` 发现我方 `NativeSandboxGrantProcess` 尚缺 `SpringBoard`。 |
| 2026-12-05 04:48 | **里程碑 A5 真机通过（fl44 `untagged-044554`）**：客户端全部 BO 以 `wb=1 share=3 leaf=0xf47`（WB-IS 硬件 IO 一致）映射；`153.821544 s` `backboardd` 提交首个真实 Metal/Vulkan IB（`0x70a36000`, 4420 B / 1105 dwords），Adreno 650 **207 µs** 消费完成（`rptr=58 polls=2 wptr_retries=0`）、`WaitFence() fence 2 seen after 1 polls`、`GetStatus -> faults=0 suspends=0`、`BoCpuUnmap/Unmap/Free` 正常回收；零 `ring timeout`、零 `cp_int`、零 SMMU fault、零 `backboardd`/`SpringBoard` 崩溃。`284.7 s` 导出时 `containermanagerd`（`ustate: caching container path`）仍在 `smp=0` 单核扫描容器，故 `SpringBoard` 尚未接管屏幕（灰屏为 `backboardd` 首帧底色）。另注：Run 1（`043946`，`uptime=79 s`，`panic_attempts=0`）在 `token=4 (6 MiB)` 后出现一次无 panic 的 `MACH Reboot`，后续可顺手去掉客户端 BO 上无用的内核 `kIOMapInhibitCache` 别名映射（仅 `SelfTestSubmitPath` 按需映射） |
| 2026-12-05 04:33 | **历史里程碑：fl43 真机跨越 M3.7（`crashed: backboardd = 0`）且首次真实客户端 `Submit` 到达 Adreno 650；定位缓存失配根因并构建 fl44（`f86e8683`）**。`fl43`（`untagged-042459`，182 s，0 panic，0 SMMU fault，`cb0_fsr=0x400`，屏幕由苹果 logo 变为灰色合成接管，4 次 `1600×2560` swap）在 `167.252 s` 收到 `backboardd` 首个真实 `SubmitIbs(0x70c36000, 4420B, 1105 dwords)`，执行到第 672 dword（`rem=433`）时触发 `cp_int=0x1`（`CP_OPCODE_ERROR`）+ `rbbm_int=0x10900200`（`HANG_DETECT`）。根因 100% 锁定：Turnip（`tu_knl_darwin.cc:1266`）在 `BoMap` **永远传 `wb=0, share=2`**，但因我们宣告了 `kParamsOwnedCoherent`，Turnip（`tu_knl_darwin.cc:1325`）在 CPU 侧用 **`kIOMapCopybackCache`** 映射 BO；我方 `A650UserClient.cpp:713` 原样透传 `0/2` 建了 **`leaf=0xe43`（Non-Cacheable）**，导致 GPU 绕过 CPU D-cache 读到旧/零 DRAM。对照 `UniXNU/drivers/Adreno740/NativeAdrenoUserClient.cpp:342-344`，修 `A650UserClient.cpp` 在 `OwnedCoherent` 下校验原参后把自有 BO 提升为 **`wb=1, share=3`（`leaf=0xf47` WB-IS）**，并同步把 `A650Cp.cpp` 的 `kHangDetectCycles` 由 `0x3ffffu`（~0.8 ms）提到 `0x1fffffu`（~6.9 ms，与 `j716f` `J716fA650Cp.c:420` 一致）。`run-host-tests.sh` PASS，`UniXNU/` 零改动，`verify-boot-artifacts: OK`，发布 `boot-fl44-20261205-0433.img`（`f86e8683…`，复用 `/tmp/agx-gpuaddon-fl43.bin`，seed 未变免 `Start over`） |
| 2026-12-05 04:19 | **fl42 实机验证整套 M4 内核 100% 通过；修插件脚本 `PosixPath` 覆盖 bridge 坑，打包 fl43（`eb746092`）**。`fl42`（`untagged-041528`，225.8 s，0 panic）实机：`SubmitMeInit` `polls=1`、`CP ready`、`CP_MEM_WRITE 0x5afe1234`、`fence 0xf00d0001 landed`、`memptrs.fence=0`、`IOKit submit path: BoAlloc -> IB execute -> WaitFence all Ok`（`ib_result=0xcafef00d`）、`StartEngine done: Ok`。但解码 `pid=58` (`backboardd`) 0x414770xx ASCII 打点读出 `PUB no device: no bundled Vulkan device meets the runti[me floor]`——核查 `libadreno_metal_bridge.a.json` 发现 `build-dagu-plugin-variant.py:214` 的 `skip_bridge_build` 仍只判 `isinstance(part, str)` 漏拦截 `PosixPath`，导致框架脚本悄悄覆写了 `dagu-metal2vulkan-floor-a6xx.patch` 版 bridge（`a4dc599e…` → `025045bb…`）。已修钩子支持 `os.PathLike` 并在入口硬校验 `.a.json` 的 `device_patch`，重跑 `build-dagu-bridge-variant.py` + `build-dagu-plugin-variant.py`（实测 `1 bridge build(s) skipped`、`pipelineLibrary:` 符号在二进制内）打 `/tmp/agx-gpuaddon-fl43.bin`（`a0074740…`，plugin CDHash `4a1b06db…`），复用 `fl42` 内核打包 **fl43（`eb746092`）**，`verify-boot-artifacts: OK`，seed 未变免 `Start over` |
| 2026-12-05 04:09 | **fl41 真机验证 SMMU 池/`ACTLR.CPRE` 清除/13 段 `HwInit` 全部通过，修 1 行 `RingEnqueue` 前置判断构建 fl42（`04431134`）**。`fl41`（`untagged-040534`）实机日志：`page table pool: pa=0xd4838000 bytes=0x69000 tables=105`、`CB0 ACTLR 0x3 -> 0x1 (CPRE bit1 cleared)`（证实 bootloader 确实留着 CPRE=1）、`tlbi sync status=0x0`、GMU cold boot phase=8 `Ok`、13 段 `HwInit` 全过（`int_mask=0x13d0e3c2 hang_int_cntl=0x4003ffff sp_nc=0x26`），随后 `SubmitMeInit()` 因 `A650Ring.cpp:55` `RingEnqueue` 误判 `!ready_`（`ready_` 在 `SubmitMeInit` 之后才置 true）返回 `Argument`。改为校验 `!ring_.cpu || !memptrs_.cpu`（`SubmitGate` 仍校验 `ready_`），重编 **fl42（`04431134`）**，`verify-boot-artifacts: OK`，`run-host-tests.sh` PASS，seed 未变（`04913b3b…`）免 `Start over` |
| 2026-12-05 04:00 | **fl40 真机定位 `A650SmmuPageTable::Alloc()` 内核分支漏建池，已修并构建 fl41（`f86f073f`）**。`fl40` 日志（`untagged-035612`）在 `63.115 s` 命中 `StartGmu() smmu map iova=0x4000: result=MemoryFailed`，因 GPU 未发布未触发插件（软件渲染正常开机至 `197.7 s`、`0` panic、4 次 `1600×2560 BGRA` swap）。根因：`A650SmmuPageTable::Alloc()` 在 `#ifdef DAGU_GPU_KERNEL` 下未调 `AllocTable(&root_)` 分配 `pool_va_` 就判 `!pool_va_` 失败，且循环把 `pool_used_` 自增至满（host 单测走 `#else` 分支未覆盖）。改为 `return AllocTable(&root_)`（一次建满连续池并切槽 0 给 `root_`），顺手在 `A650BoArena::Free` 延迟释放路径锁前快照 `ep->bytes`。重编 **fl41（`f86f073f`）**，`verify-boot-artifacts: OK`，`run-host-tests.sh` PASS，seed 未变（`04913b3b…`）免 `Start over` |
| 2026-12-05 03:46 | **三路审计 + 三路并行实现落地，构建并校验 fl40（`0100563f`）**。① **审计纠偏**：`j716f`（同 A650 + 同 21H461）时间线证伪“单靠 `sRGB` 足够”（`aeef1de` 已含 `sRGB`，4 天后 `f325804` 仍撞 `Pb3a8Xm_TlubA2Xhf_Isrc / luma_boost_lph`，靠映射 `550..555→RGBA16Float` 跑通 247 管线 + 19/19 swap）；同时核实 `floor.rs:298-302` 硬要求 `SHARED_MEMORY`，故 **GAP-10 不能删 `kParamsOwnedCoherent`**，必须通过 SMMU WB-IS 叶子兑现（`MAIR0=0x0000ff44` 小端 Attr0=NC / Attr1=WB-RWA）；另查出 `A650Cp::HwInit` 缺 UBWC/UCHE/CP_PROTECT、`SubmitIbs` 每次清零 `memptrs.fence` 破坏单调性、`CP_RB_WPTR` 缺 GMU fence 重试。② **三路并行落地**（`UniXNU/` 零改动）：`impl-m37-frontend` 新增 `patches/dagu-metal-frontend-ios17-xr10.patch` 与 `scripts/build-dagu-plugin-variant.py` staged 前端钩子，打出 `/tmp/agx-gpuaddon-fl40.bin`（`b10cd217…`，plugin CDHash `effc6636…`）；`impl-m4-cp-ring` 补齐 13 段 `A650Cp::HwInit`、`kA650Protect[39]`、`Pm4Type4`、`CP_SCRATCH2`、`CP_RB_WPTR` 200 次 GMU 重试、修单调 `memptrs.fence` 与 `ring_lock_`；`impl-m4-smmu-arena` 实现 `MapUnprivAttrs` / `LeafUnprivFor(wb,share)`（`0xE43`/`0xF47`）、清 `CB0.ACTLR.CPRE`、删 `root[0x1fe]` 踩写、补 BO Arena/SMMU/UserClient 两段式 `IOLock` 与全入口 F2 `owner` 校验、增补 20 条 host 单测。③ **集成验证**：修 3 处内核态头文件/声明编译细节 + `build-boot.sh` 空数组保护；`kernel.macho`（`66b3c499…`）、`payload.img`（`7e22dfe7…`，ADT 验 `sRGB=1/P3=0`）、`boot.img`（`0100563f…`）全部 `verify-boot-artifacts: OK`，`run-host-tests.sh` PASS；seed 未变（`04913b3b…`）免 `Start over` |
| 2026-12-05 02:40 | **fl38 二次真机：`CAEnableDeepFramebuffer` 偏好路证伪，真因是显示色域；构建 fl39（sRGB）**。`Start over (data-reset)` 后 fl38 完整开机（`untagged-222117`，`state=2`、`uptime 245 s`、`panic_attempts=0`）：`the persistent store holds no Data`=0、`device is not ready`=0，内核侧依旧零错（`204 OPEN / 198 CLOSE / 81 Alloc / 79 Map / 82 BoCpuMap`，`map refused`=0、`externalMethod`错=0），但 `crashed: backboardd`=6（206/227/238/247/256/268 s）。挂 Data 卷取到本轮新 `.ips`（`backboardd-1969-12-31-160434.00011.ips`），终止原因与 fl37 **逐字相同**（`COREANIMATION` `code=4` `SIGABRT`、`Pb3a8Xm_TlubA2Xhf_Isrc`、`luma_boost_lph` at `Color(0)`、`create_pipeline_state`）⇒ 偏好已写对（从 `payload.img` 抽 `scratch-data.img` 验 `com.apple.backboardd.plist` 三键均 False）但不影响结果。**定位拒绝点**：`.ips` 的 location 是 `Metadata{entry:luma_boost_lph, arg:5} at Color(0)`，对应 `select_param()` 的“把 color 附件当输入取色（framebuffer fetch）”分支（`fragment/color.rs:156`、`stage_io/extended_color.rs:86`）；文档明确 XR10 系列的 fetch/blend 在任何设备上都不实现。**修法**：改 `/product/artwork-display-gamut` 从 `P3`（`profiles/os/ipados-17.7.11-21H461/profile.toml:79`）为 `sRGB`，依据同 GPU（A650）同 OS train（21H461）的 `gts7xlwifi` 记录（`device-records/gts7xlwifi.toml:95,97`）与 5 块 `sheng-*` 板常态配置。建 **fl39（`fb2214be`）**，ADT 已验 `sRGB`；同时记录两个陷阱：TOML 表需写 `["adt"."product"."string"]`（写成 `["adt.product"."string"]` 静默无效）、`dagu-data-mount.py` 重建卷里 seed 未重写文件显示全 0 **不能**用来验 seed 内容 |
| 2026-12-04 22:25 | **fl37 真机验证 G2 通过（内核 GPU 驱动零报错）；`.ips` 锁定 `QuartzCore` `'b3a8'` 崩溃并构建 fl38**。fl37 跑 `771 s`、`147 BoAlloc / 143 BoMap / 149 BoCpuMap`、**`0` 次 `map refused`、`0` 次 `externalMethod` 错误** ⇒ G1/G2 全部验证通过。挂载 Data 卷抓到 3 份 `backboardd` `bug_type 309` 真实 `.ips`（`161030.00018.ips` 等），均在 `CA::OGL::MetalContext::create_pipeline_state` 因 `spec=Pb3a8Xm_TlubA2Xhf_Isrc` / `luma_boost_lph` at `Color(0)` 被 `metal2vulkan` 拒绝 `Unsupported(Format, NotImplemented)` 而 `abort_with_payload`（`COREANIMATION` `SIGABRT`）。根因（当时判断，后被 fl38 证伪为**非充分**）：`scripts/seed-data-dagu-prefs.py:39` 误写 `EXTRA_FILE = 'backboardd'`。已改为 `com.apple.backboardd` 并构建 fl38（`193f8c4b`） |
| 2026-12-04 21:45 | **fl36 真机判读：G1 验证通过，阻塞前移到 G2（BO 归属粒度）**。fl36 跑满 `585.6 s` 无死机/无 panic；`:2261` `170.928 Alloc() alloc handle=0x200000001 pa=0xd7cf3000 bytes=0x5000` 证明 4 KiB 粒度生效，全轮 **127 次 `BoMap` 成功、0 次 `overlaps`**（fl34 只有 4 次）⇒ R1/G1 结案。**新阻塞 G2**：每次 `backboardd` 在长寿命连接 `open#5`（`type=0x4147`）之后开关 3 条 0-call 短连接（`open#6` `0x41476814` / `open#7` `0x41476802` / `open#8` `0x41476803`），而 `SetOwner/ReleaseAllFor` 按 **pid** 归属 ⇒ 短连接一关闭就把长连接 5 个 BO 退掉（`msgbuf :2094` 短连接 CLOSE、`:2097-2106` Unmap/Free、`:2107` `ReleaseAllFor() … released 1 deferred 4`），长连接随后 `BoCpuMap(handle=0x5)` 得 `BadArgument`（`:2122`），进程 `SIGABRT`（`:2174` `xstat=0x6`）；pid=155 同型（`:2648` / `:2660` / `:2699` `map refused (unknown handle)` / `:2707` crashed）。修复：`A650BoArena::Entry` 新增 `owner_client`（`nullptr` = 内核内部缓冲），接口改 `SetOwner(handle, client, pid=0)` / `ReleaseAllFor(client, pid=0)`（首行 `if (!client) return 0;`、判据 `e.owner_client != client`、`Busy` 分支清 `owner_client/owner_pid` 并置 `orphaned`、日志打 `client=%p`），`A650UserClient` 的 `BoAlloc`/`clientClose`/`free` 全部改按 `this` 归属与回收（取消 `pid_ > 0` 门控，保留“先回收再 `terminate()`”），host 测试新增连接归属边界用例；代码 + host PASS，**待 fl37**。文档同步：本文件 §0/§1/§2/§3 全部改写为 G2 视野，`ARCHITECTURE.md` §0/§2/§11.4/§12 同步 |
| 2026-12-04 20:45 | **fl35 卡在 `OPEN #5`：补全停机/非 panic 调试出口的落盘钩子**。fl35 真机屏末打出 `NNNNMACH Reboot` + 两行 `MakeUserClient` 后进入死循环；`msgbuf.txt` 停在 `[147.043490] [dagu] beat t=80`、`state=2 / panic_attempts=0`，屏幕最后 ~8 行缺失。反汇编 + 源码定位：`osfmk/arm64/machine_routines.c:801-813` 的 `halt_all_cpus()` 打完 `MACH Reboot` 调 `PEHaltRestart(kPERestartCPU)`（本板无平台重启回调，返回 -1），随后 `while (1);`；而 `dagu-panic-logging.patch` 此前**只在 `panic_trap_to_debugger()` 钩了 flush**，漏掉 `halt_all_cpus()`（涵盖 `host_reboot` / `reboot_kernel` / `kdp_machine_reboot_type`）与 `DebuggerWithContext()`（非 panic 的 `Debugger()`）⇒ 最后 `0..400 ms` 的日志留在内存 `msgbuf` 里没写盘，也看不到是谁调用了 `halt_all_cpus`。修订：`DebuggerWithContext()` 在 `CPUDEBUGGERCOUNT++;` 与 `SOCD_TRACE_XNU` 之后记 `[dagu] DebuggerWithContext reason/options/caller/msg` + 回溯再 `flush_text(2)`；新增 `dagu_halt_flush(int reboot, unsigned long caller)`，由 `halt_all_cpus()` 在打印 `MACH Reboot`/`CPU halted` 之后、`PEHaltRestart()` 之前调用，记 `[dagu] halt_all_cpus reboot= caller=` + 回溯再 `flush_text(4)`。补丁已对 `xnu-10063.141.1` 原始基线 `git apply --check` 通过、host 单测 PASS；镜像 **fl36 待构建** |
| 2026-12-04 20:15 | **R1 真因反转并完成代码修复（待 fl35）**。核实 `check-xnu-granules.py`（`BCM2837`, `ARM_PGBYTES=4096`）、`NativeAdrenoUserClient.cpp:250`、`IOLib.cpp:848-872` 与 `tu_knl_darwin.cc:638,716` 后，推翻早前“Turnip 树记账 bug”判断：实际是**内核 `A650BoArena.cpp:15,52` 把 4 KiB 粒度的 `0x5000` 静默按 `0x4000` 圆整成了 `0x8000`**。已由子智能完成修复（4 KiB 粒度 `ValidateAlloc`、按 `1<<align_log2` 传物理对齐、`BoAlloc` 失败打印 `req_bytes`、新增 host 回归测试并 PASS），同步把 `GAP-10`（`OwnedCoherent` vs Non-Cacheable SMMU）标为进入 M4 后的下一拦截点。**复核后订正 3 处行号引用**（`A650BoArena.cpp:216`＝慢路径传 `kPageSize`、`:463`＝忽略 `writeback/shareability`、`A650Submit.cpp:210`＝唯一一处 `dsb sy`），并在 `ARCHITECTURE.md` §0/§2/§12 同步写入“BO 粒度 4 KiB、绝不圆整”契约 |
| 2026-12-04 19:45 | **fl34 分析完毕，R1 定性**。①撤回 fl30 的"同页放行"（`same_pages=0`，物理页不同；`Free` 按整笔 BO `Unmap` 会清别人页），重叠**永远拒绝**并打全 `overlap=/same_pages=`；②`BoFree` 的 `Result::Busy` 改回 `kIOReturnBusy`——Turnip 只在 `:752-753` 认这个码为重试，其它码走 `:754 vk_device_set_lost("deferred BoFree failed")`，等于把**正常的延迟释放**升级成设备丢失。③真机 fl34：163 s 未复位、64 OPEN/64 CLOSE、4 次 BoMap 成功、`free deferred` 2 次、**0 次客户端 Submit**。④**决定性证据**：同一个 `0x8000` 的 BO，Turnip 的 VA 树只前进 `0x5000`（轮内、跨代际两条独立关系同值），差额 `0x3000` 恰等于重叠量 |
| 2026-12-04 18:50 | **存储侧定案（顺序：先证伪"日志写坏文件系统"）**。设备实测 `SHNGROOT`（根镜像 8.74 GiB）+ `SHNGDATA`（store 32 GiB，bitmap 置位 182,393 页=2.17%、头 CRC 正确）：日志窗口 `[12,574,720,+32 MiB)` 离根镜像 **39.2 GiB**、离 store **992 MiB** ⇒ **日志写不坏文件系统**；`apfs_trim_to_prev_fsize` 是**文件截断常态**，不是损坏证据（我此前的判断已订正）。fl31 加存储失败计数 + 心跳遥测，实测 `err=0/0/0` ⇒ 死机时的 `disk2 EIO` 是**陪葬**（H2），不是死因 |
| 2026-12-04 18:30 | **两个自我订正**。①fl27 的 open 过滤"只放行 `0x4147`"误拒了 **118 次** `AGp*` 属性探针（系统按属性名编码 type），fl32 改为按**家族前缀**（高 16 位 `'AG'`）放行；②"同一镜像有时死有时不死"的元凶是**我自己的调试代码改时序**（`dagu-log-sync` 每次调用同步写、逐 selector 日志占 28% 行数、100 ms 周期），fl33 全部撤回（日志改 `dagu-gpu-trace=1` 才开） |
| 2026-12-04 11:45 | **回 GPU 主线**：删掉测试 panic 调用（`panic_mark`/强制 panic 块），`DebugUtil::panic_now` 按用户要求保留（无调用点）；`board.toml` 去掉 `dagu-panic=1` 与 `debug-point-value`。新增 `AGXDeviceUserClient::clientDied()` 与 `logExitReason()`：用 `proc_find(pid_)` 取**带引用**的 proc，记录 `p_stat/p_xstat/P_WEXIT/p_comm`，`clientClose` 与 `clientDied` 分别打 `EXIT how=…`，用来区分"客户端主动关"与"进程死了"。fl18 `5aab7529…` 待刷 |
| 2026-12-04 08:45 | **fl10 真机验证通过**（v6 生效：`committed=True crc_ok=True seq=23`、状态块 `sum_ok=True`、`prev_state=1` 正好是 fl07/fl08 崩在 mark_boot 的痕迹），但暴露两处缺陷：①**解码器**在 `head<=cap` 分支不剥前置 NUL ⇒ 首行成片空白；②**写入器**首轮 `ring_commit` 失败仍推进 `last_bufx` ⇒ 126,861 字节永久丢失且 `msg_head` 照涨，ring 头部全是零。fl11 修两处并加首轮诊断行 |
| 2026-12-04 08:30 | **根因锁定：我自己的缓冲区越界**。`native_ufs_log_read` 内部固定 `memcpy(dst, slot.data, blocks*4096)`，而我传的是 **256 字节**的 `struct boot_log_header` ⇒ 多写 3840 B 到 writer 线程内核栈 ⇒ 启动即崩。写路径恰好相反（从调用者缓冲拷出），所以 v5 只写从不触发。修法：新增 `read_header_slot()`（4 KiB 静态缓冲 + 只拷 256 B）与 `write_block_from()`（4 KiB 零填充暂存；写入路径原本也在越界**读** 256/72 字节对象）；`slot publish` 改为逐块写。fl10 待刷 |
| 2026-12-04 08:15 | **fl08 仍崩 → 回退**：`BootLog.cpp` 回退到 reflog `9842290` 的 v5 写法（只写不读、无状态块、无 slot publish），v6 全文另存 `_work/patches-proposed/bootlog-v6-wip.cpp`；`CrashDump.cpp` 暂时移出归档（source 保留）。构建 fl09 恢复可开机，v6 改造交专家重做 |
| 2026-12-04 07:45 | **fl07 启动即崩，定位为 v6 回归**：`boot_log_prepare()` 在 `NativeUfs::startRoot` 同步路径里做 `native_ufs_log_read`（以及 `commit_header` 的备份读/回读），媒体在驱动未完全启动时不可读 ⇒ `MACH Reboot` 恰在 `NativeRamBlock: driver started` 之后。**fl08** 修法：读全部移出启动路径（writer 线程延迟 200 ms 后加载上一轮 header），并用 `boot_log_prev_loaded` 做 `canRead` 门控 |
| 2026-12-04 07:15 | **BootLog v6 完成并构建**：环形流 `msg_mode=1`、状态块 block 273 每秒落盘、**双槽提交（block 0 主 + 274 备份，CRC32 + 前驱链 + 回读校验）**、panic 两阶段重试、指数回退；新增 `native_ufs_log_read` 与 `read-state-block.py`；合成窗口端到端通过（含 2.31 MB 环绕） |
| 2026-12-04 06:40 | 建立本文档；主线状态收敛为"M3：设备建出后 backboardd 崩溃"；记录崩溃报告缺失与四条下一步行动 |
| 2026-12-04 06:30 | Data 卷取证打通（seed+脏页 store，24 秒）；盘点 100 stackshot / 34 真崩溃 / 0 个 backboardd |
| 2026-12-04 06:10 | 证伪"6 MiB 连续物理导致不提交"（fl06 我们自己的 6 MiB 全走快路径成功） |
| 2026-12-04 05:30 | 修 C1/C3/C4/C6；定性"clientClose 是拆死者连接" |
| 2026-12-04 05:10 | fl06：GAP-09 分片分配落地 |
| 2026-12-04 04:45 | fl05：F1 UAF 修复 + `dagu-watch` 心跳 |

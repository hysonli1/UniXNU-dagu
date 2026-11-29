# GPU 内核笔记 —— dagu / Adreno 650 / SM8250

> **活文档，边查边写。** 最后更新：2026-11-20。
> 只读调研：本文不含任何代码改动，未构建、未 commit。
> 阅读约定：
> - 每条论断带 `文件:行号`；查不到出处的写 `待验证`，厂商 kernel 里没有的写 **厂商 kernel 未包含**。
> - 厂商源码根 = `mirror/Xiaomi_Kernel_OpenSource`（Windows 只读快照，`drivers/gpu/msm/`）。Mac 侧 `/tmp/dagu-oss` 本次**不可用**（目录不存在，见 §9-U1），所以**全部行号以 Windows 快照为准**。
> - 明确区分「厂商代码这么做」（Linux/kgsl 框架）与「我们该怎么做」（XNU + IOKit 栈）。
> - 前期调研已覆盖的内容不重复，只引用：`UniXNU-dagu/docs/research/gpu-a650.md`（44 KB，A650 深度调研）、`plans/GPU/*.md`（P0/P1a/P2a/P2b 探针记录）。

---

## 1. 一句话总览：Adreno 650 在 SM8250 里的位置

**dagu 的 GPU 是 Adreno 650（`qcom,chipid = 0x06050002`），挂在 SM8250-AC 上，是一个由 GMU 独占管理的独立供电岛 —— AP 侧不能直接给它上电，只能通过 HFI 邮箱向 GMU 投票。**

三句话展开：

1. **硬件位置**：GPU 主体（RBBM/CP/UCHE 等）在 `0x03d00000`，但它自己**没有**上电权限；旁边 `0x03d6a000` 的 **GMU**（Cortex-M3，跑高通签名固件）才是 GX 电源域的真正主人。AP 能做的只有：给 GMU 上电 → 灌固件 → HFI 握手 → 发 `GX_BW_PERF_VOTE` 之类的投票。这条链在 §6 逐拍展开。
2. **软件位置（iOS 侧）**：要变成「能用的 GPU」需要一整套 IOKit 图形栈（IOGPUFamily → Metal → Adreno KMD → SMMU/Turnip）。**这套东西今天在 dagu 上不存在，而它也不影响「能不能出桌面」**（§2 给出两块板的实测反证）。
3. **在 UniXNU 里的位置**：官方驱动只有 `Adreno740`（A740 / SM8550）。A650 的驱动是 alioth 板从 `Adreno740` fork 出来的 `drivers/Adreno650`，**明确不可上游推送**（`alioth.toml:330`：「The GPU driver compiled in this image is reference/repo/Adreno650, which cannot be pushed to an upstream repo.」）。而 **alioth = SM8250-AC + chipid 0x06050002 = 与 dagu 完全同一颗 GPU、同一套寄存器块**（`alioth.toml:305,308`），这是本文最重要的定位事实：**dagu 的 GPU 不是「没有参照」，而是「参照不可上游」**。

### 1.1 寄存器块一览（实测 DT，非推断）

| 块 | 基址 | 大小 | 出处 |
|---|---|---|---|
| GPU 主体（RBBM/CP/virtio） | `0x03d00000` | `0x40000` | `plans/GPU/GPU-FACTS-DEVICE.md` §1.1 |
| `cx_dbgc` | `0x03d61000` | `0x800` | 同上 |
| GMU | `0x03d6a000` | `0x30000` | 同上 §1.2 |
| GMU PDC cfg / seq | `0x0b290000` / `0x0b490000` | `0x10000` 各 | 同上 |
| `isense_cntl` | `0x03d8b000` | `0x2000` | 同上 §1.1 |
| GPUCC | `0x03d90000` | `0x9000` | 同上 |
| GPU SMMU（含 TCU `0x03dc2000+0x20`） | `0x03da0000` | `0x10000` | 同上 §1.3 |
| **RSCC** | `0x03de0000` | `0x10000` | 同上 §1.1（**挂在 kgsl-3d0 节点上，不在 GMU 节点**） |
| `qdss_gfx` | `0x06900000` | `0x80000` | 同上 §1.1 |

> `chipid 0x06050002` 与 alioth 记录逐字相同（`alioth.toml:308`：「Adreno 650 on SM8250-AC; chip id 0x06050002; blocks GPU 0x3d00000, GMU 0x3d6a000, GPUCC 0x3d90000, SMMU 0x3da0000.」）。⇒ **alioth 的寄存器/时序结论可以直接拿来校验 dagu**，不需要从 A740 逆推。

---

## 2. ⭐ 无 GPU 路径：桌面不依赖 GPU（最重要，先写这节）

### 2.1 结论先行

**GPU 不是「出桌面」的门槛。** iOS 的窗口服务在 CPU 上做合成，把成品像素写进它自己 `IOMobileFramebuffer` 映射的那块扫描输出；GPU 只影响「谁来画这一帧」，不影响「这一帧能不能进显存」。这条结论有两块板的正向实测 + 一块板的早期记录，且**我们自己这块板（dagu）已经在走同一条路**。

### 2.2 证据原文（逐字摘录，带 `文件:行号`）

**证据 B1 —— nx769j（SM8650 / Adreno 750），显示区 `status = "device-verified"`**

`UniXNU/docs/.vitepress/device-records/nx769j-xwsjjctz.toml:271`（display 区 `limits`，第一项）：

> "Presentation is a CPU copy into the firmware framebuffer: no GPU composition, no DSI or panel control and no backlight control."

`...nx769j-xwsjjctz.toml:269`（display 区 `findings`，第 5 条）：

> "iOS renders the 1125 x 2436 iPhone X canvas centred on the 1116 x 2480 panel. Every frame is a CPU copy into the GOP framebuffer."

`...nx769j-xwsjjctz.toml:334`（**GPU 区** `limits`，第一条 —— 这是最关键的一句）：

> "Graphics draw hangs at the CCU cache flush and buffer fill/update returns wrong data; only image clear and compute are correct. **iOS still composes on the CPU (backboardd is not a GPU client), so the desktop is unchanged.**"

同一行还给了成立条件：「The A750 (gen7_9_1) CCU/cache behaviour that wedges the graphics draw is not resolved...」⇒ 即使 GPU 画不了图，桌面照旧。

配套的「真的画出东西了」记录（`nx769j-xwsjjctz.toml`）：

> `:289` "The Apple logo is drawn: backboardd creates a 1125x2436 BGRA surface and swaps frames into AppleCLCD"
> `:296` "The iOS 16 lock screen with date, clock, camera button and home indicator; the wallpaper fills in over a minute (row skipsetup)."

**证据 B2 —— alioth（SM8250-AC / Adreno 650，与 dagu 同 GPU），GPU 区 `status = "device-verified"`**

`UniXNU/docs/.vitepress/device-records/alioth.toml:347`：

> "The plan's control is satisfied in the stronger form: the same image with the accelerator but without the plugin bundle (the original Data seed) shows no crash at all, which is the software-rendering fallback the plan predicts."

同一条断言在三份同族记录里逐字重复（同一份板级记录的镜像）：
- `alioth-bangbang0822.toml:374`
- `alioth-taishang1024.toml:323`
- `alioth-yang232138.toml:347`

**这是最强的一条证据**：它不是「没装 GPU 驱动也能出桌面」，而是「**装了 GPU 加速器、面板照样由 CPU 路径供给**」。同一份记录的 `:352` 结尾把这层关系写死：

> "... backboardd (slot 0, peak 4096) plus mediaserverd opening the device. ... **No frame is presented yet (GPUSWAP validate 0); the panel content is the CPU copy path.**"

再往前，`:327` 说明 GPU 合成晚于 CPU 路径到来，而且**更慢**：

> "The GPU hand-off now presents, measured 2026-11-06 on boot-g1: one argument turns gpu offered 0 done 0 into gpu offered 59 done 59 fail 0 ... The same round is 3.5 times slower than the CPU path, 60 accepted swaps in 190 s against 210 ..."

**证据 B3 —— whyred（Adreno 5xx，更早的板）** `whyred.toml:353`：

> "No Adreno 5xx driver; the first milestones use the firmware framebuffer and software rendering."

**反向证据（诚实记录，不要当成「无条件成立」）** `sirius-huajifruit.toml:359`（`next_action`）：

> "Find why the presented frames are black: with no Adreno GPU driver CoreAnimation gets no GPU work done (gpu offers=0); check whether backboardd can fall back to software rendering or needs a GPU, and whether the default_fb_surface miss at 224.9 s matters."

⇒ 存在「无 GPU 驱动 → 帧全黑、`gpu offers=0`」的板（sirius）。所以准确表述是：**GPU 不是必要条件，但「没有 GPU」必须搭配一条可用的 CPU 提交路径**（`IOMobileFramebuffer` 的 surface 被正确认领、`default_fb_surface` 不 miss）。这正好是 §3 要查的东西。

### 2.3 这两块板是在什么配置下做到的

**(a) nx769j —— 树里根本没有 GPU family**

- `nx769j-xwsjjctz.toml:267`（display `configuration`）："GopFramebuffer is selected, but CONFIG_XNU_NATIVE_LEGACY_DISPLAY and CONFIG_XNU_NATIVE_MOBILE_DISPLAY are off... The OS profile leaves out **IOSurface, IOMobileGraphicsFamily, IOGPUFamily and AppleM2ScalerCSCDriver**, whose classes would clash."
- 显示走 `package/display`（houji 的 `IOSurfaceRoot` + `AppleCLCD`），扫描输出直接取 GOP 帧缓冲：`:267` / `:269`。
- 启动参数里**没有任何 GPU 开关**。display 区的两轮 device 证据（`:257`、`:287`）参数是：

  ```
  -v debug=0x8 native-ufs-root=1 launchd_unsecure_cache=1 sheng-aks=1 sheng-data-persist=2 sheng-data-reset=1
  ```

  而 GPU 区的证据（`:320`、`:340`）才带 `sheng-smp=1 armcpu-spi-ipi=1 nx769j-gpu=8`。
  ⇒ **「出桌面」的那几轮，GPU 开关是关的。**

**(b) alioth —— GPU 在场，但面板仍由 CPU 供给**

- `alioth.toml:317`：`board.toml` 用 `pipa-gpu=<mode>`；`:324`：带 `pipa-gpu=<n>` 启动后读 `GPUROW` 行。
- 关键控制实验在 `:347`：**同一镜像 + 加速器 + 去掉插件 bundle（原版 Data seed）** = 不崩、软件渲染兜底。
- `:319`：`PIPA_GPU_ACCELERATOR=0` 时模式 12 直接编掉（该内核没有 `IOAccelerator` 类）。
- `:327`（GPU 真的接管扫描输出那一轮）：`sheng-fb-gpu=1`；并注明 `NativeGOPresenter.cpp:122` 在 CPU 拷贝模式下返回 `kIOReturnUnsupported`。
  ⇒ 这是个**二选一开关**：CPU 拷贝路径存在时，GPU presenter 自己让位。

**(c) dagu 现在的配置（我们已经在同一条路上）** `UniXNU-dagu/board.toml`：

- `:151-152` `skip_setup_tool = "scripts/seed-data-skip-setup.py"`，`skip_setup_args = ["--no-auto-dim"]`
  （语义见 `UniXNU/scripts/seed-data-skip-setup.py:10-20`：只合并 5 个 preference plist + 建 4 个 container 目录；`--no-auto-dim` 关掉 30 秒自动息屏）。
- `:174-188` `kernel_args` 里的显示一组：`offline-legacy-pm=1`、`offline-legacy-phase=4`、`offline-legacy-register=1`、`offline-legacy-gop=1`、`offline-legacy-transfer=1`、`offline-legacy-cpu-present=1`、`offline-legacy-retire=1`、`offline-legacy-validate=1`。
  ⇒ 我们用的正是 **`NativeLegacyDisplay` 的 CPU 提交路径**（`board.toml:183-186` 注释：`NativeLegacyDisplay.cpp:603/795/796` —— the display copies the client's surface into the scanout it mapped）。
- `:281` `"display-scale" = 2`（`/chosen/display-scale`；FrontBoard 的 `preferredScale` 链：`MobileGestalt → CADisplayMode → FrontBoard`，见 `board.toml:276-280` 注释）。
- 对比 nx769j 用的 `GopFramebuffer + AppleCLCD`，dagu 用的是 `NativeLegacyDisplay`；**两者都是 CPU 拷贝**，机制不同、结论相同。

### 2.4 `FORCE_SOFTWARE_RENDERER` / `CI_ENABLE_METAL_GPU` / `lite` 的真实消费者

这一节按「有没有消费者」逐个查到底，因为这三个名字在文档里看着像开关，实际不是。

**(1) `FORCE_SOFTWARE_RENDERER` / `CI_ENABLE_METAL_GPU` —— 我们树里零消费者**

- 全仓（`UniXNU/`、`UniXNU-dagu/`、`uefi-dagu/`，含 `.py/.plist/.toml/.md/.c/.cpp/.mm/.h`）grep：**代码里 0 命中**，只出现在文档两句：
  - `UniXNU/docs/guide/skip-setup.md:89`（以及中文版 `docs/zh/guide/skip-setup.md:88`）
  - 25 份 sheng 系 device-record 的同一句，例如 `device-records/sheng.toml:43`
- 原文（`docs/guide/skip-setup.md:89`）：
  > "On sheng with iPadOS 27.0.1 (24A446), `lite=1` keeps `iconservicesagent` available on demand. IconRendering uses Metal. **The job sets `FORCE_SOFTWARE_RENDERER=0` and `CI_ENABLE_METAL_GPU=0`.** The stock J820 profile gives the agent a 15 MiB inactive hard limit and a 1,224 MiB active soft limit."
- 生成 Data seed 的工具 `UniXNU/scripts/seed-data-skip-setup.py`（全文 107 行）**不写任何 launchd plist / EnvironmentVariables**：`merge_pref()`（`:32-39`）只改 `/private/var/mobile/Library/Preferences` 下的 preference，实际只有 5 个文件（`:72-87`）。
  ⇒ **这两个变量是 Apple 自家 `iconservicesagent` 的 launchd job plist 里本来就有的环境变量**，由 Apple 二进制（IconRendering / CoreAnimation）读取。文档那句话描述的是**原厂 plist 的内容**，不是我们的行为。
  ⇒ **在我们树里它们是「死字符串，无消费者」**：既不由我们写入，也没有任何代码读它。`=0` 的语义（按名字反推）是「不要强制软件渲染」，即**允许** Metal；把它当成「打开软件渲染」的开关会读反。**`待验证`**：Apple 侧真实语义无法从本仓验证。

**(2) `lite` —— 真名 `sheng-lite`，消费者是 sheng 板级 `BootWatchdogPolicy.c`，且只在 iPadOS 27 路径编入**

- 真实消费者链：
  - `UniXNU/scripts/build-sheng-source-storage.py:215` 注释：「The launchd job policy (`disable-watchdogd, lite, disable-jobs, setup`) that BootProgress carries on iPadOS 17; the kernel runs it after the Data mount.」
  - 同一文件 `:210-215`：只有 `UNIXNU_IOS_VERSION` 主版本 `>= 27` 时才把 `BootWatchdogPolicy.c` 加进 source storage（`if int(...) >= 27:`）。
  - 即：**这是 sheng 侧的板级组件（`device_source('BootWatchdogPolicy.c')`），不属于任何共享 kit**。
- 语义（有实测的）：
  - `lite=1`：禁用一批 launchd job，含两个壁纸 extension（`alioth.toml:258` / `alioth-bangbang0822.toml:290` / `alioth-yang232138.toml:258`：「sheng-lite=1 disables the two wallpaper extensions by label (com.apple.NanoUniverse.AegirProxyApp.AegirPoster and com.apple.WatchFacesWallpaperSupport.KaleidoscopePoster) because they faulted with SIGBUS on a userspace pointer every boot」）。
  - `lite=2`：追加禁用 `com.apple.iconservices.iconservicesagent`（`aston.toml:31`、`sheng-111027866.toml:31`、`sheng-3364789753.toml:31`），代价是「All app icon artwork was missing from the photographed Home Screen and Dock」（`:38`）。
  - `asteroids` 记录补充：`lite=1` 还会禁用 coreduetd / PerfPowerServices 等（`asteroids-filipnavara.toml:273`）。
- **对 dagu 而言 `lite` 是死字符串**，这一点由我们自己的板级文件写死：
  `UniXNU-dagu/board.toml:190-193`：
  > "The other sheng switches (disable-watchdogd/lite/appsync/staged-apps/no-lc/boot-ui-focus4/offline-apfs-load) are **consumed by sheng-side probe code this port does not have**, so they are deliberately not added."
  且 dagu 的 OS profile 是 `ipados-17.7.11-21H461`（`board.toml:216` 附近 `[package.defconfig]`），主版本 17 < 27 ⇒ 即使加了 `lite`，`BootWatchdogPolicy.c` 也不会被编译进来。

> 与「之前 sheng 那批 boot-arg」同样的性质：**文档里能写成开关，代码里没有消费者**。凡是这类名字，本文一律标为「死字符串」并给出 grep 结论。

### 2.5 结论：要复制「无 GPU 出桌面」，我们需要做什么

**对「桌面出现」这件事：什么都不用做。** GPU 不是门槛，`board.toml` 已经把 dagu 放在 CPU 提交路径上（§2.3c）。我们要修的**不是** GPU，而是「第一帧之后不再提交」的用户态/能力问题 → §3。

**如果要复制 GPU 本身**，唯一可参照的是 alioth（同 chipid 0x06050002、同寄存器块、GPU 区 `device-verified`），但要接受三个已知代价：

1. 驱动**不可上游**（`alioth.toml:330`：`reference/repo/Adreno650` 无法推到上游，且其两个本地提交只能在这台机器复现）；
2. GPU 合成路径**比 CPU 路径慢 3.5 倍**（`alioth.toml:327`：190 s 内 60 次 swap vs 210 次）；
3. GPU 带来的收益是 **Metal/Turnip 渲染能力**（App 画面、壁纸、游戏），不是「桌面出现」——桌面在 GPU 之前就已经在了。

⇒ **优先级修正建议**：把 GPU 从「出桌面的前置」降级为「桌面之后的增强」。当前唯一挡路的是 §3。

---

## 3. ⭐ backboardd 提交帧的前提：它什么时候往 `IOMobileFramebuffer` 交帧

### 3.1 交帧链路（谁在什么时候调什么）

`backboardd`（CoreAnimation 的 render server）是 `IOMobileFramebuffer` 的客户端。它只做三件事：拿到已发布的 display 服务 → `validateSwap`（校验一帧）→ `swap`（提交，即 kick）。我们的实现把上游 `IOMobileFramebufferLegacy` 的 **180 个方法按 vtable 重定位绑上**（无符号表，见 `plans/DISPLAY/STATUS.md:15`），所以「交帧」最终落到 `NativeLegacyDisplay::kickOnce()`（`UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp:602`）。

**kick 有四个触发源**（这是理解「为什么停了」的关键）：

| # | 触发源 | 源码 |
|---|---|---|
| 1 | 客户端提交新 swap | `kickSwapQueue()` 覆盖（`:591`） |
| 2 | **vsync 客户端注册**（selector 72） | `:440-446`：「Selector 72's registration of a vsync client ends in kickSwapQueue (slot 290), which arms the tick」 |
| 3 | 上一帧 retire 后的 re-kick | `:587-589`（int-143：不 re-kick 的话每帧都晚一帧） |
| 4 | vsync 定时器 | `:448-458`，且 `armVsync()` 只在 `vsyncWanted()` 为真时武装（`:437-438,443`） |

⇒ **推论（这就是「只交 1 次」最重要的候选解释）**：如果没有 vsync 客户端，而 backboardd 又不再提交新帧，那么 kick 天然只会发生一次。**这可能是正确行为**（静态画面不重绘），也可能是 backboardd 已经判断"显示不可用"而停止渲染 —— 两者必须靠计数器区分（§3.3），不能靠肉眼看屏幕。

### 3.2 提交的前提清单（我们实现侧必须成立的状态）

以下每条都带源码位置，按「最可能挡路」排序：

| # | 前提 | 不满足时的症状 | 源码 |
|---|---|---|---|
| 1 | **电源状态字被通告**（`announcePoweredByFirmware()`） | user client 的 **selector 6 永远返回 `kIOReturnBusy`**，**compositor 永不呈现** | `:501-508`（注释原文：「without it the user client's wait (selector 6) answers kIOReturnBusy forever and the compositor never presents」），调用点 `:530` |
| 2 | **`IOMFBNumLayers.MaxNumLayers = 1`**（`publishOneLayer()`） | CoreAnimation 把全屏层当独立层交给 `IOSurfaceAccelerator`，而本板没有它 ⇒ **backboardd abort：`Failed to create IOSurfaceAccelerator`** | `:514-520` |
| 3 | `offline-legacy-transfer=1` | `stat(3)`，直接返回不复制 | `:603-605`；dagu 已开（`board.toml:186`） |
| 4 | `logicalPM`（PM 订阅）非 0 | `stat(3)` | `:605`；订阅见 `:544` |
| 5 | `bootMapping`（GOP 映射）非 0 且 `primary` 为真 | `stat(3)` | `:605` |
| 6 | `start()` 全链成功（display start → publishOneLayer → startVsync → startDirect） | 服务不发布/无 workloop | `:509-513`；timer/workloop 注册失败即 `kIOReturnNotReady`（`:312-315`） |
| 7 | 存在**已验证**的 pending 请求 | `stat(4)`，kick 空转 | `:607-608`；validate 表只有 **8 槽**（`:200`），槽满会丢指针（int-131，`:197-199`） |
| 8 | surface 合法：`metaCast("IOSurface")`、descriptor 为 `IOMemoryDescriptor`、bounds/尺寸/format/planes、`PE_current_console` 与 boot mapping 同址同几何 | `native_legacy_transfer_observed(kIOReturnNotReady/…)` | `:644-657` |
| 9 | `native_legacy_prepare_scanout()` 成功 | 内核文字控制台还占着帧缓冲，采集端返回 NotReady | `:662`；成功后 `dagu_video_console_active=0`（`plans/DISPLAY/STATUS.md:22`） |
| 10 | `/chosen/display-scale` 存在 | `FBSDisplayMode cannot be configured as requested` ⇒ SpringBoard **和** mediaserverd 一起死 | `board.toml:281`；机制见 `plans/DISPLAY/STATUS.md:31-44` |
| 11 | default fb surface 由 `IOSurfaceRoot` 工厂创建，而不是"扫描输出缓冲自己" | transfer 变成 framebuffer→framebuffer，帧"交上了但屏幕不变" | `docs/porting/display.md` Step 2.3；踩坑记录 `SPRINGBOARD-TRAP-STATUS.md:345-347`（原文：「surface 描述的是**扫描输出缓冲本身**，所以 transfer 是 framebuffer→framebuffer（自己传给自己）」） |
| 12 | 客户端不因耗时放弃 | 单帧复制 143–285 ms（实测注释），60 Hz 渲染循环自己降频/挂起 | `:743-748`（「143-285 ms per swap either way」） |

### 3.3 判据：读这 4 个计数器就能定位停在哪

`native_legacy_swapstat[16]` 的索引语义在源码里写死了（`:68-70` 注释原文）：

> "[0] swaps validated, [1] kicks, [2] kicks refused for a swap in flight (transferred), [3] refused while the display is not ready, [4] with no validated head, [5] direct flips refused for a latch in flight, [6] fence waits begun, [7] swaps that took the copy path, [8] blank frames, [9] flips, [10] latches, [11] retires, [12] validation to flip over 100 ms, [13] the longest (us), [14] their total (us), [15] most swaps"

| 读数形态 | 结论 | 下一步 |
|---|---|---|
| `[0]=1 [1]=1 [11]=1` 之后全不动 | **只有一帧被校验、被 kick、被 retire** ⇒ 之后没有任何人再提交 ⇒ 走 §3.4-R1 | 先证明 vsync 客户端是否存在 |
| `[1]` 涨而 `[3]` 涨 | display 未 ready（`logicalPM`/`primary`/`bootMapping`） | 查 `native_legacy_pm_observed` |
| `[1]` 涨而 `[4]` 涨 | 没有已验证请求（validate 没进来 / 8 槽丢指针） | 查 validate 行与槽占用 |
| `[1]` 涨而 `[2]` 涨 | `transferred` 卡住，上一帧永不 retire | 查 fence/GPU 完成路径（`:403`、`:799`） |
| `[6]` 涨而 `[11]` 不涨 | fence 等待永不满足 | 查 vsync/fence 源 |
| `[7]` 涨而屏幕不变 | 走了复制路径但源不对（自传自 / 全黑） | 查 §3.2-11、`native_legacy_frame_colors_observed` |

> **重要更正（别被旧日志误导）**：历史行 `DAGU-SWAP validate=N accepted=1 reason=0`（`SPRINGBOARD-TRAP-STATUS.md:340`）是**逐行**语义 —— 每行说"这一帧校验通过（accepted=1）且 reason=0"，**不是累计帧数**。要判"总共交了几帧"必须读 `swapstat[0]`/`[1]`/`[11]`，或 `native_legacy_frames` 系计数器。

### 3.4 「只交 1 次就停」的排查方向（按概率排序）

- **R1 vsync 客户端缺失 / vsync 从未 fired**（`:437-458`）。
  证据源：`native_legacy_vsync_observed(event,hz)` 的 6 个事件 —— `4`=startVsync 装好、`0`=armed、`1`=fired、`2`=没有客户端所以停、`3`=落后补齐。
  **第一个动作**：在 bootlog 里找这 6 个事件的 sludge；`4` 出现但 `0/1` 从不出现 ⇒ 客户端没注册（或注册被 family 吞掉），kick 只剩"新帧提交"一条腿。
- **R2 电源字没通告**（`:501-508`）。
  **第一个动作**：看 `selector 6` 是否返回 Busy / `native_legacy_pm_observed` 的 status；`announcePoweredByFirmware()` 是否在 `:530` 那条路径上真的被调用（`primary && bootMapping`）。
- **R3 层数属性缺失 ⇒ backboardd abort**（`:514-516`）。
  **第一个动作**：串口日志 grep `IOSurfaceAccelerator`。命中即确诊，无需再看计数器。
- **R4 validate 8 槽回收不及时 ⇒ 某帧永不 retire ⇒ `transferred` 长期为真**（`:196-208`、`:606`）。
  **第一个动作**：读 `[2]`（in-flight refused）。持续增长且 `[11]` 不跟 ⇒ 有帧泄漏在 validated 表里。
- **R5 复制太慢，客户端自己停**（`:743-748`，143–285 ms/swap）。
  **第一个动作**：读 `[13]`（最长）与 `[14]`（总时长）；同时看 `[12]`（>100 ms 的帧数）。若几乎每帧都 >100 ms，先优化复制再谈"为什么不交帧"。
- **R6 帧交上了但屏幕没变（自传自）**（`SPRINGBOARD-TRAP-STATUS.md:345-347`）。
  **第一个动作**：`native_legacy_frame_colors_observed`（四色带直方图）+ `native_legacy_frame_observed`；若颜色分布恒为上一次的内容 ⇒ 源 surface 就是扫描输出。

### 3.5 交叉板对照（读数长什么样）

- alioth（同 A650）：`GPUSWAP validate 0` 明确表示「一帧都没有被校验」（`alioth.toml:352`），而同一个板在 GPU 接管时 `gpu offered 59 done 59 fail 0`（`:327`）—— 说明"offer/validate/done"这套计数器在别的板已被用来定位过同类问题。
- alioth 另有 `GPUFRAME gpu offered 830 done 830 fail 0` + `GPUFB nonblack 990/1000 luma 246`（`:376`）：**判"帧到没到屏"要看非黑像素与亮度，不要只看计数器涨没涨**。
- nx769j：`backboardd creates a 1125x2436 BGRA surface and swaps frames into AppleCLCD`（`:289`）—— 另一条实现（AppleCLCD 而非 NativeLegacyDisplay），同样的"surface → swap"形状。

⇒ **本节给出的排查顺序**：先 R3/R2（一分钟内能排除的硬 abort）→ 再读 `swapstat` 定位 R1/R4 → 最后才碰 R5/R6（性能与内容正确性）。**不要在没读计数器的情况下改代码。**

---

## 4. 硬件结构：GMU vs GPU 主体、供电域、时钟复位、中断、SMMU

厂商 kernel 的窗口证据都来自 `drivers/gpu/msm/`（下称 `msm/`）。

### 4.1 三层结构：GPU 主体 / GMU / PDC

| 层 | 内容 | 位置 | 谁控制 |
|---|---|---|---|
| **GPU 主体** | CP、RBBM、UCHE、SP/TP/VPC/RB 等 | `0x03d00000 + 0x40000` | 上电后由 AP（我们的内核）直接读写 |
| **GMU** | Cortex-M3 + TCM + AHB fence + HFI 队列（队列内存**在 DDR 里**，由 `gmu->hfi_mem` 描述） | `0x03d6a000 + 0x30000` | 跑高通签名固件；**它是 GX 电源的唯一合法主人** |
| **PDC** | Power Domain Controller，GMU 睡眠/唤醒的 always-on 逻辑，两块 | `0x0b290000+0x10000`（cfg）、`0x0b490000+0x10000`（seq） | 固件内部使用；AP 只映射，不主动写 |

- GMU 固件入口：`a6xx_gmu_fw_start()`（`msm/adreno_a6xx_gmu.c:1048`）→ TCM 装载（`load_gmu_fw`，`:1077`，仅 `TCM_BOOT` 模式）。
- HFI 队列基址：`A6XX_GMU_HFI_QTBL_ADDR = gmu->hfi_mem->gmuaddr`（`:1099-1101`）。
- **PDC 窗口我们从未访问**（`plans/GPU/GPU-FACTS-DEVICE.md` §1.2 注明：P2b 探针只映射了 `pdc_cfg`，`pdc_seq` 从未被访问）。

### 4.2 供电域：GX / CX / SPTPRAC / RSCC

| 域 | 覆盖 | 状态寄存器 | 判「开」的位 | 源码 |
|---|---|---|---|---|
| **GX** | GPU 主体 + GPU 自己的 GDSC | `A6XX_GMU_SPTPRAC_PWR_CLK_STATUS` | `bit6 = GX_GDSC_POWER_OFF`、`bit7 = GX_CLK_OFF`；两者都 0 才算开 | `:818-835` |
| **CX** | GMU、GPU SMMU 等 | `A6XX_GPU_CC_CX_GDSCR` | **`bit31`** | `:841-850` |
| **CX（quirk 变体）** | 同上，但走 regulator | `gmu->cx_gdsc`（`regulator_is_enabled`） | — | `:845-846`，DT quirk `qcom,gpu-quirk-cx-gdsc`（`msm/adreno.c:799`） |
| **SPTPRAC** | GMU 内的 always-on 子域 | `A6XX_GMU_SPTPRAC_PWR_CLK_STATUS` | `bit3 = POWERON_STATUS`、`bit2 = POWEROFF_STATUS` | `:755-788` |
| **RSCC** | RPMh 的 GPU 侧仲裁器 | `A6XX_RSCC_TCS{0,1,2,3}_DRV0_STATUS` | `bit0`（每路都要 polling 到 1） | `:739-753` |

**SPTPRAC 上电的完整写法**（这是 A650 必做的一步，`adreno_has_sptprac_gdsc()` 为真时）：

```
GX_SPTPRAC_POWER_CONTROL <- 0x00778000         // POWERON_CTRL_MASK  (:755, :775)
poll SPTPRAC_PWR_CLK_STATUS & BIT(3) == BIT(3)  // 超时 10 ms        (:759, :778-785)
```

**GX 供电的两条路（关键分歧）**：

1. **vendor 正路：只能问 GMU 要。** `a6xx_gmu_gfx_rail_on()`（`:875-880`）把 `perf_idx` 换算成 `default_opp`，再走 HFI/regulator 投票。
2. **我们探针走的路：直接写 GDSCR。** 这不违反寄存器协议（GDSCR 可写，实测 `pwr_on=1`），但**绕过了 GMU 的记账**，所以必须自己补 keepalive，否则固件随时可以把 GX 收回（`plans/GPU/GPU-STATUS.md` §5 #4：`A6XX_GMU_GMU_PWR_COL_KEEPALIVE`，`msm/a6xx_reg.h:1047`、`msm/adreno_a6xx.c:1010`）。
3. **vendor 还有一条"把 GX GDSC 从 GMU 手里抢过来"的路径**：`gmu->gx_gdsc` 存在时 `regulator_enable/disable`（`:1265-1280`，注释「Switch gx gdsc control from GMU to CPU」）。**A650 上这条路径是否存在，取决于 DT 里给没给 `gx_gdsc` regulator —— `待验证`**（我们的 DT 摘录里只有 `kgsl-3d0` 的五个 reg 窗和 `qcom,skip-init`，没看到 gx/cx gdsc 的 regulator 名）。

### 4.3 时钟：CBCR 的两个位是命门

- 时钟由 DT 的 `gmu_clocks` / `gpu_clocks` 列表给出，驱动用 `devm_clk_get(&gmu->pdev->dev, cname)` 逐个取（`msm/kgsl_gmu.c:1000`）。
- **CBCR 语义**（实测，`plans/GPU/GPU-STATUS.md` §5 #3）：**bit31 = halt，bit0 = enable**。
- 实测值：`gpu_cc_ahb_clk` CBCR = `0x00000001`（en=1, halt=0）、`gpu_cc_cx_gmu_clk` CBCR = `0x00004ff1`（bit0=1, bit31=0）。
- **坑**：固件启动后会**重新门控**这些时钟 ⇒ 时钟必须在读 CSR 之前重新确认，而不是"上电时开过就一直开"。这条直接进 §7。
- 另一条实测（`alioth.toml:332` 的对照物）：`gcc_gpu_memnoc_gfx_clk` 在 GPU 跑起来时读到 `CLK_OFF` —— 说明 **memnoc/axi 这类 GCC 时钟的 CBCR 不能当作 GPU 是否在跑的判据**。

### 4.4 复位：CM3 的三个寄存器

| 寄存器 | 语义 | 源码 |
|---|---|---|
| `A6XX_GMU_CM3_SYSRESET` | **1 = 保持复位，0 = 出复位**（写 0 后必须 `wmb()` 再轮询） | `:387-390`（boot）、`:492`（再置 1 复位）、`:1249` |
| `A6XX_GMU_CM3_CFG` | 必须写 **`0x4052`**：清掉 snapshot 可能留下的 NMI 位，否则 CM3 直接进 NMI handler 不跑 `__main` | `:1106-1111` |
| `A6XX_GMU_CM3_FW_INIT_RESULT` | 启动完成判据：`& 0x1FF == 0x100`（老固件 `<= 0x20010004` 则等 `0xBABEFACE` 全字） | `:366-373`, `:391-393` |

**协作式复位**（fault 恢复用，我们也可能用得上）：`CX_GMU_WDOG_CTRL <- 0` + `HOST2GMU_INTR_SET <- BIT(17)`（`:1687-1688`）。

### 4.5 中断

| 中断 | 号 | 用途 | 出处 |
|---|---|---|---|
| GPU（CP/RBBM） | **SPI 300**，level high | GPU 主体 | `alioth.toml:341`（K40 vendor tree 复核）；nx769j 同（`nx769j-xwsjjctz.toml:329`） |
| GMU HFI | SPI 304 | HFI 队列 | `nx769j-xwsjjctz.toml:329`（「SPI 304 and 305 for hfi and gmu」） |
| GMU | SPI 305 | GMU 自身 | 同上 |
| GPU SMMU | SPI 672–685（10 条，`0x2a0..0x2ad`） | SMMU 全局/上下文/TCU | `plans/GPU/GPU-FACTS-DEVICE.md` §1.3 |

**⭐ 关键实测结论：固件从不抬 host 中断。** `gmu2host` 里只有固件自己置的位，HFI 应答**只能靠轮询队列**（`plans/GPU/GPU-STATUS.md` §5 #7）。所以：
- 不要把「HFI 中断没来」当成握手失败；
- 我们的 `HfiWaitOnce` 是轮询实现，这是**正确**的，不是临时手段；
- 反过来说，**中断掩码（`A6XX_INT_MASK`）配错会静默吃掉 CP 的完成信号**——这是 A6xx 上非常常见的坑（见 `alioth.toml:349`：A6xx 的 `A6XX_INT_MASK` 是 11 项之和 `0x03d0e242`，而 A7XX 是 `0x33d283c2`；把 A7XX 的掩码写到 A6xx 上会掩掉 `CP_IB1/CP_IB2`，把「hang」变成「fence 永远不来」）。

### 4.6 GPU SMMU

- 窗口：`kgsl-smmu@3da0000` = `0x03da0000+0x10000`，**TCU** `0x03dc2000+0x20`，运行期 TBU `0x03dc5000+0x1000`、`0x03dc9000+0x1000`（`GPU-FACTS-DEVICE.md` §1.3）。
- 流映射（nx769j 同代记录，`nx769j-xwsjjctz.toml:329`）：**GPU = stream 0/1，GMU = stream 5**。dagu 的 GMU 侧 `iommus = <&kgsl_smmu 5 0x400>`（`GPU-FACTS-DEVICE.md` §0 保留假设）。
- **EXIDS 模式**：本 SMMU 的 `ID0.EXIDS=1` ⇒ `SMR` bit31 是 **RES0**，有效位是 **`S2CR` bit10（EXIDVALID）**，SID/MASK 是 16 位。我们的探针曾按 legacy 写法配流，导致 `REJECTED`；修法是先把槽写成规范 FAULT 字 `0x00020000`（`alioth.toml:336-337`：「this part's idle slots read 0x000203ff, which is FAULT type with CBNDX 0xff left in the low byte」）。
- **⚠️ 与 §4.2 的联动**：**GX 上电后清 `GBIF_HALT` = 让 GPU 向未编程的 SMMU 发交易 = 静默重启**（`plans/GPU/GPU-STATUS.md` §5 #1）。我们踩过（`boot-gbif-20261120`）。

---

## 5. 寄存器地图（按模块分组，基址 + 偏移 + 位域）

### 5.0 两个换算约定（必须先记住，否则"访问别人的寄存器"）

1. **`a6xx_reg.h` 里的所有 `A6XX_*` 宏都是 word offset（÷4 已做），基准是 GPU 基址 `0x3d00000`**，不是各窗基址。
2. **GMU 寄存器**（宏值 ≥ `0x1A800`）用 `gmu_core_reg*` 访问，内部会减去 `gmu2gpu_offset`：
   `gmu_core_regwrite()`：`offsetwords -= gmu2gpu_offset; reg = reg_virt + (offsetwords<<2)`（`msm/kgsl_gmu_core.c:221-241`；`is_register_offset` 在 `:190-197` 做越界 WARN）。
   ⇒ **GMU 窗口内字节偏移 = 宏值 × 4 − 0x6A000**。校验：`CM3_SYSRESET = 0x1F800` → `0x7E000 − 0x6A000 = 0x14000`，与 nx769j 记录「CM3_SYSRESET lands at gmu + 0x14000」逐字一致（`nx769j-xwsjjctz.toml:332`）。
3. GPU 窗口内字节偏移 = 宏值 × 4（基址 `0x3d00000`）；GPUCC 窗口内 = 宏值 × 4 − 0x90000。

### 5.1 GMU 块（基址 `0x03d6a000`，窗口 `0x30000`）

| 偏移 | 宏（word） | 名称 | 位域/值含义 |
|---|---|---|---|
| `0x00204` | `0x1A881` | `GX_SPTPRAC_POWER_CONTROL` | 写 `0x00778000`=上电、`0x00778001`=掉电（`:755-756`） |
| `0x14000` | `0x1F800` | `CM3_SYSRESET` | **1=保持复位，0=出复位**；写 0 后必须 `wmb()`（`:388-390`） |
| `0x14004` | `0x1F801` | `CM3_BOOT_CONFIG` | 写 `gmu->load_mode`（TCM_BOOT） |
| `0x1404C` | `0x1F813` | `CX_GMU_WDOG_CTRL` | 协作复位前置：写 0（`:1687`） |
| `0x14070` | `0x1F81C` | `CM3_FW_INIT_RESULT` | **`&0x1FF == 0x100` 才算启动完成**；老固件等 `0xBABEFACE`（`:366-373,391-393`） |
| `0x140B4` | `0x1F82D` | `CM3_CFG` | **必须写 `0x4052`**：清掉 snapshot 留下的 NMI 位（`:1106-1111`） |
| `0x1430C` | `0x1F8C3` | `GMU_PWR_COL_KEEPALIVE` | 非 0 请求 GMU 保持 GX 上电（`msm/a6xx_reg.h:1047`、`msm/adreno_a6xx.c:1010`） |
| `0x14340` | `0x1F8D0` | `SPTPRAC_PWR_CLK_STATUS` | **bit2=SPTPRAC_OFF, bit3=SPTPRAC_ON(status), bit4=SP_CLK_OFF, bit6=GX_GDSC_OFF, bit7=GX_CLK_OFF**；bit6/7 都 0 ⇒ GX 在（`:818-822`） |
| `0x14608` | `0x1F982` | `HFI_SFR_ADDR` | 写 chipid（压缩 minor/patch，见 `:1116-1126`） |
| `0x14610` | `0x1F984` | `HFI_QTBL_INFO` | 写 1（`:1101`） |
| `0x14614` | `0x1F985` | `HFI_QTBL_ADDR` | 写 `gmu->hfi_mem->gmuaddr`（`:1099`） |
| `0x14644` | `0x1F991` | `GMU2HOST_INTR_CLR` | 写 ack 位清中断 |
| `0x14648` | `0x1F992` | `GMU2HOST_INTR_INFO` | 固件→host 的 ack 位；**OOB ack 在这里轮询** |
| `0x14650` | `0x1F994` | `HOST2GMU_INTR_SET` | host→固件门铃（OOB 请求位写这里） |
| `0x14654` | `0x1F995` | `HOST2GMU_INTR_CLR` | 清门铃 |
| `0x1465C..0x14668` | `0x1F997..0x1F99A` | `HOST2GMU_INTR_EN_0..3` | **门铃位的使能闸门**：不置位，写进 SET 的位会被固件丢弃（实测：固件只留 `EN_0=bit0`；全置 1 会把 `FW_INIT_RESULT` 顶成 `0x900`） |
| `0x14730` | `0x1F9CC` | `GENERAL_7` | 写 1 = 打开 TCM retention（`:1065`） |
| `0x24C14` | `0x23B05` | `AO_HOST_INTERRUPT_STATUS` | AO 域中断状态 |
| `0x24C40` | `0x23B10` | `AO_AHB_FENCE_CTRL` | **写 0 = ALLOW 模式**，之后才能安全读 GX/GMU 寄存器（`:1667-1678`） |
| `0x24C44` | `0x23B11` | `AHB_FENCE_RANGE_0` | 启动前置写 `GMU_FENCE_RANGE_MASK`（= `0x80A008A0`，见 §6.3） |
| `0x24C4C` | `0x23B13` | `AHB_FENCE_STATUS` | 回读确认 fence 真的 ALLOW |
| `0x08FE0/4/8` | `0x1CBF8/9/A` | `BOOT_SLUMBER_OPTION` / `GX_VOTE_IDX` / `MX_VOTE_IDX` | 只在 `a6xx_gmu_gfx_rail_on()` 前置路径里写；值见我们的探针注释（`DaguGpuSmmuProbe.cpp:2825`） |

### 5.2 GPU 主体块（基址 `0x03d00000`，窗口 `0x40000`）

| 偏移 | 宏（word） | 名称 | 位域/值含义 |
|---|---|---|---|
| `0x00840` | `0x210` | `RBBM_STATUS` | **读回 `0x1` = RBBM 空闲、GPU 活着**；`0x00800005` = CP/GPU busy（alioth 实测，`alioth.toml:332`）；精确位定义 **厂商 kernel 未包含**（`a6xx_reg.h` 只给偏移） |
| `0x00058` | `0x00016` | `RBBM_GBIF_HALT` | 注意：**和下面的 `GBIF_HALT` 不是一个寄存器** |
| `0x0F114` | `0x3c45` | `GBIF_HALT` | `bit0=CLIENT_HALT`、`bit1=ARB_HALT`（`:891-892`）；`GX_HALT` 是另一个掩码（bit0，`GBIF_HALT_ACK` 域） |
| `0x0F118` | `0x3c46` | `GBIF_HALT_ACK` | 回读 halt 是否生效 |
| `0x3E000` | `0xF800` | `RBBM_SECVID_TSB_TRUSTED_BASE_LO` | **这就是我们日志里的 `tsb` 四连读**（`0xF803,0xF800,0xF801,0xF802`，见 `DaguGpuSmmuProbe.cpp:3080-3082`） |
| `0x3E004` | `0xF801` | `RBBM_SECVID_TSB_TRUSTED_BASE_HI` | 同上 |
| `0x3E008` | `0xF802` | `RBBM_SECVID_TSB_TRUSTED_SIZE` | 同上 |
| `0x3E00C` | `0xF803` | `RBBM_SECVID_TSB_CNTL` | 同上；**Secure Video 的 TSB，正常应全 0（未启用）** |
| `0x3E040` | `0xF810` | `RBBM_SECVID_TSB_ADDR_MODE_CNTL` | 地址模式 |
| `0x0FD00` | `0xF400` | `RBBM_SECVID_TRUST_CNTL` | TrustZone 信任配置 |
| `0x02000` | `0x800` | `CP_RB_BASE` | ring 基址低 32 位 |
| `0x02008` | `0x802` | `CP_RB_CNTL` | A6xx 取值含 `NO_UPDATE`（`0x20c`，见 `alioth.toml:349`） |
| `0x020C0/4` | `0x830/0x831` | `CP_SQE_BASE` lo/hi | SQE 微码基址 |
| `0x02110` | `0x844` | `CP_APRIV_CNTL` | A650 带 `ADRENO_QUIRK_HAS_HW_APRIV`，实测写 `0x6e` 可回读 |
| `0x02120` | `0x848` | `CP_ME_INIT`（经 ring 发） | A6xx 是**单条 8 dword 的 `CP_ME_INIT`（opcode 0x2f）**，三个硬件上下文，`0x20000000`；**没有** A7XX 的 `CP_THREAD_CONTROL` 和上电寄存器列表（`alioth.toml:349`） |

### 5.3 GPUCC（基址 `0x03d90000`，窗口 `0x9000`）

| 偏移 | 宏（word） | 名称 | 位域 |
|---|---|---|---|
| `0x0100C` | `0x24403` | `GPU_CC_GX_GDSCR` | **bit31 = GX 电源状态**（我们在探针里读 `0x100C`，`DaguGpuSmmuProbe.cpp:2883`）；另有 `RETAIN_FF_ENABLE = BIT(11)`（`:760`，掉电前要置） |
| `0x0106C` | `0x2441B` | `GPU_CC_CX_GDSCR` | **bit31 = CX 电源状态**（`:848-849`） |
| `0x01078` | — | `gpu_cc_ahb_clk` CBCR | **bit31=halt，bit0=enable**；实测 `ahb=0x1`（常量见 `DaguGpuSmmuProbe.cpp:141`） |
| `0x01098` | — | `gpu_cc_cx_gmu_clk` CBCR | 同上；实测 `cxgmu=0x4ff1`（`:142`） |
| `0x01120` | — | `gmu_clk_src` CMD_RCGR | **bit0=CMD_UPDATE、bit1=ROOT_EN**（探针用 `ROOT_EN\|CMD_UPDATE` 重开 GMU 时钟源，`:3353`） |
| `0x01124` | — | `gmu_clk_src` CFG_RCGR | 实测 `0x602`，源选择位在 `[10:8]`（`:2002-2003` 注释） |
| —（GCC） | — | `gcc_gpu_memnoc_gfx_clk` | **不能当 GPU 是否在跑的判据**：GPU 在跑时它读 `CLK_OFF`（`nx769j-xwsjjctz.toml:332`） |

### 5.4 RSCC（`0x03de0000`，或 GMU 窗口 + `0x23000` 的旧 SoC 回退）

- 取窗逻辑：`rscc = adreno_dev->rscc_virt`（DT 给了 `rscc` 就用它，dagu 是 `0x3de0000`）；否则 `gmu_core.reg_virt + 0x23000`（`msm/adreno_a6xx_gmu.c:73-78`）。
- 寄存器（word）：`TCS0_DRV0_STATUS=0x346`、`TCS1=0x3EE`、`TCS2=0x496`、`TCS3=0x53E`（`a6xx_reg.h:1135-1138`）⇒ 字节 `0xD18 / 0xFB8 / 0x1258 / 0x14F8`。
- **判据：每路 `bit0` 都要 polling 到 1**，四路全过才算 RPMh 交接完成（`:739-753`）。另见 `:81-89` 的初始化序列（`RSC_STATUS0_DRV0=bit24`、`PDC_SLAVE_ID_DRV0=1`、`HIDDEN_TCS_CMD0_*`）。

### 5.5 cx_dbgc / gx_dbgc / qdss

- `cx_dbgc` 窗口 `0x03d61000 + 0x800`、`qdss_gfx` `0x06900000 + 0x80000`（`GPU-FACTS-DEVICE.md` §1.1）；**gx_dbgc 在 DT 里没有单独窗口**，`A6XX_DBGC_CFG_DBGBUS_*`（`a6xx_reg.h:575-590`）是从 `cx_dbgc` 访问的 DBGBUS 选择/触发寄存器（`SEL_A..D 0x600-0x603`、`CNTLT 0x604`、`CNTLM 0x605`、`OPL 0x606`）。
- **这些是总线级调试通道，我们从未写过**（也没有理由写：DBGBUS 触发会额外拉高功耗并可能影响时序）。**厂商 kernel 未包含** gx_dbgc 的独立窗口定义 ⇒ 与我们的 DT 一致（没有就是没有）。

### 5.6 中断掩码

- `A6XX_INT_TSB_WRITE_ERROR = 28`（`a6xx_reg.h:32`）——注意：**TSB 写错误是有独立中断位的**，这为我们 §7 里"tsb 读挂死"提供了一个可观测角度。
- A6xx 的 `A6XX_INT_MASK` 全值 = `0x03d0e242`（11 项之和，逐项取自 `a6xx.xml.h`），**A7XX 是 `0x33d283c2`**；写错会把 `CP_IB1/CP_IB2` 掩掉（`alioth.toml:349`）。

---

## 6. A650 正确的上电时序（GMU 冷启动 → HFI → GX → 初始化）

### 6.0 厂商调用链（先看全貌，再逐步）

```
[a6xx_gmu_enable 系列]
  └─ a6xx_gmu_fw_start(device, GMU_COLD_BOOT)      adreno_a6xx_gmu.c:1048
       ├─ (quirk) CX_FAL_INTF <- 1                 :1059-1060   veto FAL10
       ├─ GENERAL_7 <- 1  (TCM retention)          :1065
       ├─ _load_gmu_rpmh_ucode() / rpmh_power_on_gpu():1069-1071
       ├─ load_gmu_fw()  (仅 TCM_BOOT)              :1075-1084
       ├─ CM3_FW_INIT_RESULT <- 0                   :1096
       ├─ CM3_BOOT_CONFIG <- load_mode              :1097
       ├─ HFI_QTBL_ADDR / QTBL_INFO <- 1            :1099-1101
       ├─ AHB_FENCE_RANGE_0 <- GMU_FENCE_RANGE_MASK :1103-1104
       ├─ CM3_CFG <- 0x4052                         :1111
       ├─ HFI_SFR_ADDR <- chipid                    :1116-1126
       ├─ PWR_COL_CP_MSG <- log info                :1128-1132
       ├─ a6xx_gmu_power_config()                   :1135
       ├─ load_gmu_version_info()                   :1138
       ├─ a6xx_gmu_start()                          :1140 → :363
       ├─ (QUIRK_HFI_USE_REG) a6xx_gmu_gfx_rail_on():1144-1150 → :875  ← OOB 路径
       ├─ a6xx_gmu_sptprac_enable() (idle_level<SPTP_PC) :1152-1156 → :766
       └─ a6xx_gmu_hfi_start()                      :1158 → hfi_start(kgsl_hfi.c:695)
```

**A650 的 catalog 事实**（`adreno-gpulist.h:1221-1247` 的 `adreno_gpu_core_a650`，与 `:1249-1276` 的 `a650v2`）：`features = ADRENO_64BIT|RPMH|GPMU|IOCOHERENT|CONTENT_PROTECTION|IFPC|PREEMPTION|ACD|LM|APRIV`；`gmu_major=2`；`gmufw_name="a650_gmu.bin"`、`sqefw_name="a650_sqe.fw"`、`zap_name="a650_zap"`；`gmem_size = SZ_1M+SZ_128K`（注释「verified 1152kB」）；`prim_fifo_threshold=0x00300000`（v1 是 `0x00300200`）；`veto_fal10=true`、`pdc_in_aop=true`、`protected_regs=a620_protected_regs`、`disable_tseskip=true`。
⇒ **`v2` 与 `v1` 的差异只在 `hang_detect_cycles`（`0x3ffff` vs `0xcfffff`）和 `prim_fifo_threshold`**，其它完全相同 —— 移植时不要以为换了 minor 就要改一套表。

### 6.1 Step 0：CX 域（GMU 的"地基"）

| 项 | 内容 |
|---|---|
| 前置 | 无（这是第一步） |
| 做什么 | ① GPUCC 里 `gpu_cc_ahb_clk`、`gpu_cc_cx_gmu_clk` 的 CBCR：**清 bit31(halt)、置 bit0(enable)**；② 确认 `GPU_CC_CX_GDSCR.bit31 = 1`；③ （若 idle_level < SPTP_PC）给 SPTPRAC 上电 |
| 期望 | `CX_GDSCR bit31=1`、两条 CBCR 读回 `bit31=0,bit0=1`（实测 `0x1` / `0x4ff1`） |
| 怎么验证 | 读回三条寄存器（我们探针 `DaguGpuSmmuProbe.cpp:3042-3054` 已有现成代码，打印 before/after 两组） |
| 出处 | `:848-849`（CX）、`:755-785`（SPTPRAC）、`plans/GPU/GPU-STATUS.md` §5 #3 |

> 我们的 CX 路径是稳定的：`boot-clocks-20261120` / `boot-gpuwin-20261120` 都完整返回（`plans/GPU/GPU-STATUS.md` §3）。

### 6.2 Step 1–3：固件装载 + CM3 出复位

| 步 | 写什么 | 期望 | 出处 |
|---|---|---|---|
| 1 | `GENERAL_7 <- 1` | TCM retention 打开 | `:1065` |
| 2 | 固件**按零长度块头解析**（`GMU_BLK_TYPE_PREALLOC_REQ` 等元数据块先出现），再 TCM 装载 | 装载成功 | `:1199-1223`、`:1077` |
| 3 | `CM3_FW_INIT_RESULT <- 0`（清陈旧值）、`CM3_BOOT_CONFIG <- load_mode` | — | `:1096-1097` |
| 4 | `HFI_QTBL_ADDR <- hfi_mem->gmuaddr`、`HFI_QTBL_INFO <- 1` | 队列表地址正确 | `:1099-1101` |
| 5 | `AHB_FENCE_RANGE_0 <- GMU_FENCE_RANGE_MASK`（**`0x80A008A0`**） | fence 区间登记，之后才能被 ALLOW 打开 | `:1103-1104` |
| 6 | `CM3_CFG <- 0x4052` | 清 NMI 位，避免 CM3 直接进 NMI | `:1106-1111` |
| 7 | `HFI_SFR_ADDR <- chipid`（**minor<<12 \| patch<<8，高 16 位保留**） | 固件拿到芯片 ID | `:1116-1126` |
| 8 | `CM3_SYSRESET <- 0`，随后 **`wmb()`** | CM3 出复位 | `:388-390` |
| 9 | 轮询 `CM3_FW_INIT_RESULT`：`&0x1FF == 0x100` | 固件启动完成 | `:366-373`, `:391-393` |
| 10 | `HFI_CTRL_INIT <- 1` → 轮询 bit0 | HFI 通道就绪 | 见我们的探针实现与 `plans/GPU/GPU-STATUS.md` §2.1 |

**我们实测的期望值**（`plans/GPU/GPU-STATUS.md` §2.1）：

```
cold start success phase=8 blocks=16 reset_verified=0 fw_version=0x20010008
fw_init_result=0x00000100 hfi_status=0x00000001 ready(fw=1 hfi=1)
```

⇒ `fw_version=0x20010008` 意味着 **GMU_VER_MAJOR=2**，所以走 **HFI v2 路径**（`hfi_start` 的 `GMU_VER_MAJOR >= 2` 分支，`kgsl_hfi.c:748`）。

### 6.3 Step 4：HFI 握手（顺序就是协议，不要重排）

`hfi_start()`（`kgsl_hfi.c:695-776`）的真实顺序：

| # | 消息 | 条件 | 源码 |
|---|---|---|---|
| 0 | 先**强制对齐每个队列的 read_index = write_index**（不清会 `Index Error`） | 总是 | `:707-719` |
| 1 | `H2F_MSG_GMU_INIT`（HFI v1 的 legacy 消息） | **仅 a630 / a615 家族** | `:721-726` |
| 2 | `H2F_MSG_FW_VER = 1` | 总是 | `:728` → `hfi_verify_fw_version` `:619` |
| 3 | `H2F_MSG_PERF_TBL = 4`（`dcvstbl`，v1 用 `hfi_send_dcvstbl_v1`） | `hfi_ver < 2` 用 v1 | `:732-737` |
| 4 | `H2F_MSG_BW_VOTE_TBL = 3` | 总是 | `:739` |
| 5 | `H2F_MSG_FEATURE_CTRL = 11`：ECP（若 `ADRENO_ECP`）、ACD、LM | `hfi_ver >= 2` | `:748-762` |
| 6 | `H2F_MSG_CORE_FW_START = 14` | `hfi_ver >= 2` | `:764` |
| 7 | `H2F_MSG_TEST = 5`（"不再发更多 HFI"） | 老版本 + `QUIRK_HFI_USE_REG` | `:768-772` |
| 8 | 置 `GMU_HFI_ON` 标志 | — | `:774` |

- 我们的实测 8 条全部 ack（`plans/GPU/GPU-STATUS.md` §2.2）：`id=1 fw_ver`、`id=4 performance`、`id=3 bandwidth`、`id=11 feature_ecp`、`id=11 feature_clocks_on`、`id=11 feature_bus_on`、`id=11 feature_rail_on`、`id=14 core_start`、`id=10 start`、`id=30 gx_bw_perf_vote`。
- **注意 `id=11` 出现四次**：ECP + 三个 feature（`clocks_on`/`bus_on`/`rail_on`）—— 我们的实现把它们拆成四条，厂商是 ECP/ACD/LM 三条 + 各自的 payload，语义等价但**报文数量不同**。厂商的真值在 `hfi_send_feature_ctrl`（`:418-438`）、`hfi_send_acd_feature_ctrl`（`:681`）、`hfi_send_lm_feature_ctrl`（`:658`）。
- **HFI 应答只能轮询**（固件不抬 host 中断，`plans/GPU/GPU-STATUS.md` §5 #7）；`HOST2GMU_INTR_EN_*` 只置需要的那一位，全置 1 会把 `FW_INIT_RESULT` 顶成 `0x900`（§5 #8、我们探针 `:2833-2837` 的注释也记录了同一现象）。

### 6.4 Step 5：GX 上电（**两条互斥路径，A650 走第二条**）

| 路径 | 触发条件 | 做法 | 源码 |
|---|---|---|---|
| **A. OOB boot slumber** | `ADRENO_QUIRK_HFI_USE_REG`（DT `qcom,gpu-quirk-hfi-use-reg`） | 写 `BOOT_SLUMBER_OPTION=OOB_BOOT_OPTION`、`GX_VOTE_IDX=ARC_VOTE_GET_PRI`、`MX_VOTE_IDX=ARC_VOTE_GET_SEC`，再 `a6xx_gmu_oob_set(oob_boot_slumber)` | `:875-890`、调用点 `:1144-1150`；quirk 属性名 `adreno.c:794` |
| **B. HFI 投票**（**A650 走这条**） | 无该 quirk | `gmu_dcvs_set()` → `hfi_send_req(gmu, H2F_MSG_GX_BW_PERF_VOTE=30, &req)`，`req = {ack_type=DCVS_ACK_BLOCK, freq=num_pwrlvl-1-pwrlvl, bw}` | `kgsl_gmu.c:500-543`、`:539` 条件；消息号 `kgsl_hfi.h:172` |

- **A650 的 DT 里没有 `qcom,gpu-quirk-hfi-use-reg`**（实测属性清单见 `plans/GPU/GPU-FACTS-DEVICE.md` §1.3：只有 `qcom,skip-init`、`qcom,no-dynamic-asid`）⇒ 路径 A **不会被调用**。
- 我们的实测恰好印证路径 B 有效：`id=30 (gx_bw_perf_vote) -> success` 之后 `gx_gdscr=0xf8222800 (pwr_on=1)`（`plans/GPU/GPU-STATUS.md` §2.3）。
- 补充事实：`req.freq` 是**反向索引**（`num_gpupwrlevels - gpu_pwrlevel - 1`），且 **`gpu_pwrlevel >= num_gpupwrlevels-1` 直接 `-EINVAL`**（`:521-524`）—— 想推最高频就不能用最低索引，这一点很容易写反。
- 上电后**必须**补 `GMU_PWR_COL_KEEPALIVE`（`0x1430C`），否则 `pwr_on=1` 只是一个快照，固件随时收回（`plans/GPU/GPU-STATUS.md` §5 #4）。我们探针在 `DaguGpuSmmuProbe.cpp:3075` 写了它，回读 1。

### 6.5 Step 6：GPU 初始化（上电之后才允许碰主体）

顺序（`adreno_a6xx.c` 的 `hw_init` / `rb_start` / `cp_init`，以及我们的移植）：

1. **fence 必须先 ALLOW**：`AO_AHB_FENCE_CTRL <- 0` + `wmb()` + **回读确认**（§7 详述）。
2. `RBBM_SECVID_TSB_*`（`0xF800-0xF803`）—— 这是**第一条 GPU CSR 读**，也是我们挂死的地方。
3. `RBBM_STATUS`（`0x210`）：期望 `0x1`（空闲）。
4. hwcg（`a650_hwcg_regs`，`adreno-gpulist.h:1169`）、`prim_fifo_threshold`。
5. SMMU 流表（EXIDS 模式，§4.6）。
6. CP：`CP_RB_BASE/CNTL`、`CP_SQE_BASE`、`CP_APRIV_CNTL`、`CP_SQE_CNTL` 清 halt、`CP_ME_INIT`（A6xx 单条 8 dword，opcode `0x2f`，三个硬件上下文，`0x20000000`；**没有** A7XX 的 `CP_THREAD_CONTROL`）。

### 6.6 ⭐ 专节：我们的 OOB 门用错了分支（真 bug）

**源码事实（已逐行复核）** `msm/adreno_a6xx_gmu.c:606-618`：

```c
if (!adreno_is_a630(adreno_dev) && !adreno_is_a615_family(adreno_dev)) {   // ← 通用分支
        set   = BIT(30 - req * 2);
        check = BIT(31 - req);
        if (req >= 6) { dev_err(... "OOB_set(0x%x) invalid\n", set); return -EINVAL; }
} else {                                                                    // ← a630 / a615 分支
        set   = BIT(req + 16);
        check = BIT(req + 24);
}
```

- **A650 落在"通用分支"**：`adreno_is_a615_family()` 只认 `A615/A616/A618/A619`（`adreno.h:1218-1224`，注释明写 "All the derived chipsets from A615 needs to be added to this list"），A650 不在其中；`adreno_is_a630()` 也不成立。A650 有自己的一族：`adreno_is_a650_family()`（`adreno.h:1244`，注释「A650 is derived from A640 but register specs has been changed hence do not belongs to A640 family」）。
- **`oob_boot_slumber = 6`**（`kgsl_gmu_core.h:66`）⇒ 通用分支的 `req >= 6` 判断**命中** ⇒ **A650 上 `a6xx_gmu_oob_set(oob_boot_slumber)` 返回 `-EINVAL`，vendor 自己会拒绝。**
- ⇒ **`a6xx_gmu_gfx_rail_on()`（`:875-890`）在 A650 上必然失败**（它唯一的返回值就是 `oob_set(oob_boot_slumber)`）。这也解释了为什么 A650 只能走 §6.4 的路径 B。

> **对任务简报的一处更正**（我复核后必须纠正，否则会误导后续实现）：简报把分支写成了「a630/a615 → `BIT(30-2*req)`；其他 → `req>=6` 就 EINVAL」。源码正好相反：**`BIT(30-2*req)/BIT(31-req)` 是通用分支（A650 走这里），`BIT(req+16)/BIT(req+24)` 才是 a630/a615 分支**。结论不变（A650 上 OOB boot slumber 被 vendor 拒绝），但**实现时不要再去找"a630 的 30/31 编码"——那是 A650 自己的编码，只是 `req=6` 被前置的 `>=6` 判断挡掉了**。

**我们探针的实际做法**（`UniXNU-dagu/package/DaguGpuSmmuProbe.cpp:2848-2875`）：

```c
const unsigned requestBits[3] = { 22u, 16u, 30u };
const unsigned ackBits[3]     = { 30u, 24u, 31u };
```

- **`22/30` 是 upstream drm-msm 的 `GMU_OOB_BOOT_SLUMBER`**（`drivers/gpu/drm/msm/adreno/a6xx_gmu.h:136-138`，探针注释 `:2843-2847` 引用了它）；
- **`16/24` 是 `oob_gpu`**，也就是 vendor 里 a630/a615 分支的编码；
- **`30/31` 是 `req=0`**（`30-2*0=30`，`31-0=31`）。

三次全超时（`plans/GPU/GPU-STATUS.md` §4）⇒ 与源码结论一致：**A650 不该在这个门上找答案**。正确做法是 §6.4 路径 B（HFI `GX_BW_PERF_VOTE`），我们的 `id=30 success` 已经证明它工作。

**改用路径 B 后要同步删掉的东西**：`BOOT_SLUMBER_OPTION/GX_VOTE_IDX/MX_VOTE_IDX` 这三个前置写（`:2827-2829`）在路径 B 下没有意义（它们只服务于 OOB 请求），留着只会让人以为时序依赖它们。

### 6.7 我们卡在哪一步（用本节的步骤号定位）

`boot-keepalive-20261120` 的日志（`plans/GPU/GPU-STATUS.md` §0/§4）：

```
dagu-cp: gx_on=1 pwr=0x00000000 gpu_window=1     ← Step 5 成功（GX 在）
dagu-cp: keepalive=1 -> 0x00000001               ← Step 5 的 keepalive 写成功
dagu-cp: sptprac before=0x00000000               ← Step 6 之前的状态读成功
        ← 之后无输出（挂点：tsb 四连读）          ← Step 6 的第 1 条 GPU CSR 读
```

⇒ **卡在 Step 6 的第一步**，不是 Step 5。这与 §7 的结论互相印证。

---

## 7. 读 CSR 前必须满足的条件清单（用于查「GX 上电后读 `tsb` 锁死总线」）

### 7.1 清单（厂商代码里所有「读寄存器前必须成立」的条件）

| # | 条件 | 厂商源码 | 判据 | 我们的现状 |
|---|---|---|---|---|
| 1 | **AHB fence = ALLOW** | `adreno_a6xx_gmu.c:1667-1678`（snapshot）、`:1341-1342`（slumber 末尾） | 写 `AO_AHB_FENCE_CTRL(0x24C40) <- 0`，**`wmb()`**，**回读确认**，然后才读 GX 寄存器 | ⚠️ **写过，但位置在 GX 上电之前**（`DaguGpuSmmuProbe.cpp:2880`），GX 上电后没有再写 ⇒ 见 §7.2 |
| 2 | **GX 在** | `:829-835`（`a6xx_gmu_gx_is_on`） | `SPTPRAC_PWR_CLK_STATUS` 的 bit6/bit7 都为 0 | ✅ 日志 `pwr=0x00000000` |
| 3 | **CX 在** | `:841-850` | `GPU_CC_CX_GDSCR.bit31 = 1`（或 CX regulator enabled） | ✅ `boot-clocks` 轮已验证 |
| 4 | **SPTPRAC 状态允许** | `:858-868` | bit2/bit4 都为 0 才算 on | ✅ `sptprac before=0x00000000` |
| 5 | **时钟未门控** | CBCR：bit31=halt / bit0=en；`gpu_cc_ahb_clk` = GPUCC+`0x1078`、`gpu_cc_cx_gmu_clk` = GPUCC+`0x1098` | `ahb=0x1`、`cxgmu=0x4ff1` | ✅ 但我们只在读 CSR 前**一次**确认（`:3042-3055`），固件之后可能重新门控 |
| 6 | **GBIF 未被 halt** | `adreno_a6xx_gmu.c:380-381`（GMU 出复位**前**清）、`adreno.c:2130` | 写 `A6XX_GBIF_HALT(0x3c45) <- 0`；halt 断言时 **事务 stall 而不是 fault** | ❌/⚠️ 见 §7.3：成功那次清了，失败那次没清 |
| 7 | **keepalive 已置** | `msm/adreno_a6xx.c:1010-1018`（`GMU_PWR_COL_KEEPALIVE`） | 写 1；注释（`:824-828`）明说"GX 状态检查只有在 keepalive 置位或能保证电源不变时才可信" | ✅ `keepalive=1 -> 0x1` |
| 8 | **读的偏移在窗口内** | `kgsl_gmu_core.c:190-197` | `gmu_core_is_register_offset()` 否则 WARN 并 **静默返回不读** | ✅ 我们的 `Read32` 直接访问映射，无此保护 ⇒ **越界不会报错，只会读别人的寄存器** |
| 9 | 门铃位被 enable 覆盖 | `HOST2GMU_INTR_EN_0..3`（§5.1） | 不置位则写进 `INTR_SET` 的位被丢弃 | ✅ 我们每次临时置位（`:2853-2854`） |
| 10 | SECVID 相关寄存器只在 secured 模式才有意义 | `adreno.c:1983-2003`（`_set_secvid`，仅 `mmu.secured`）、`adreno_a6xx.c:212-228`（`enable_64bit` 写 `TSB_ADDR_MODE_CNTL=1`） | 非 secure 启动时这 4 个寄存器**本来就是全 0**（与我们的读数一致） | ⚠️ 我们在 hw_init 之前读它们，见 §7.3 |

### 7.2 ⭐ fence：最可能的锁死原因（含代码对比）

**厂商的做法（唯一权威写法）** `msm/adreno_a6xx_gmu.c:1667-1678`：

```c
if (a6xx_gmu_gx_is_on(device)) {
        /* Set fence to ALLOW mode so registers can be read */
        kgsl_regwrite(device, A6XX_GMU_AO_AHB_FENCE_CTRL, 0);
        /* Make sure the previous write posted before reading */
        wmb();
        kgsl_regread(device, A6XX_GMU_AO_AHB_FENCE_CTRL, &val);
        dev_err(device->dev, "set FENCE to ALLOW mode:%x\n", val);
        adreno_snapshot_registers(device, snapshot, a6xx_gmu_gx_registers, ...);
}
```

三点必须同时具备：**先写 0 → `wmb()` → 回读确认**，然后才碰 GX 侧寄存器。注意厂商读 **GMU** 寄存器（`a6xx_gmu_registers`）时**不**需要 fence，只有读 **GX** 寄存器（`a6xx_gmu_gx_registers`）前才需要 —— 这正是"fence 属于 GX→AHB 那条路"的证据。

**我们的做法** `UniXNU-dagu/package/DaguGpuSmmuProbe.cpp:2876-2889`：

```c
Write32(kWinGmuWin, 0x24c40u, 0u);   /* AO_AHB_FENCE_CTRL <- 0 = ALLOW */
Barrier();
... Read32(kWinGmuWin, 0x24c40u) / 0x24c4cu   /* 回读确认，有 */
```

形式对了（写 0 + barrier + 回读），但**位置错**：

- 它发生在 `GmuOobGpuSet()` 的**末尾**，也就是**GX 上电之前**；
- 之后 `GmuHfiStartup()` 才发 `H2F_MSG_GX_BW_PERF_VOTE=30` 把 GX 拉起来（§6.4 路径 B）；
- 而厂商在**每次 slumber 结束/快照前都会重写一次** fence ALLOW（`:1341-1342`、`:1669`）⇒ **fence 是会被固件重新关上的状态，不是一次写永久生效**。
- 我们的 `GmuHfiStartup` 在 GX 上电后、读 `tsb`（`:3080`）之前，**没有任何 fence 写**。

⇒ **结论（高置信）：GX 上电后、第一条 GX CSR 读之前，缺少一次 fence ALLOW（写 0 + wmb + 回读）。** 修法是把 `:2880` 的三行搬成一个小函数，在 `:3078`（`sptprac before` 读完之后、`tsb` 读之前）**再执行一次**，并且**保留** `:2880` 那次（不冲突，多写一次无害）。

### 7.3 `tsb` 读挂死的候选原因（按证据强度排序）

> `tsb` 四连读 = `RBBM_SECVID_TSB_CNTL(0xF803)` + `TRUSTED_BASE_LO(0xF800)` + `_HI(0xF801)` + `SIZE(0xF802)`，即 `0x3E00C/0x3E000/0x3E004/0x3E008`（`DaguGpuSmmuProbe.cpp:3080-3082`；宏见 `msm/a6xx_reg.h:434-437`）。这是**我们 GX 上电后读的第一条 GPU 主体寄存器**。

**C1（最强）：fence 关着**（§7.2）。
一次启动的对比证据：`boot-cpb-20261120` 在 `tsb` 之前**没有**异常、读回四个 0 与 `rbbm_status=0x1`（`plans/GPU/GPU-STATUS.md` §2.4）；`boot-keepalive-20261120` 在 `sptprac before` 之后立即静默重启（§0）。两次代码在这条路径上的差异只有 keepalive 与 GBIF 两处（§7.3-C2）——**fence 的"缺失"是两次都缺**，所以它解释不了"一次成一次败"，但能解释"为什么这条读比其他 GMU 读更脆弱"。
**第一个动作**：在 `tsb` 读之前插 fence ALLOW + 回读打印，看值是否真为 0。

**C2（很强）：GBIF halt 断言中 ⇒ 事务 stall**。
- 厂商在 GMU 出复位**之前**无条件清 `GBIF_HALT`（`:380-381`，注释：「We may have asserted gbif halt as part of reset sequence which may not get cleared if the gdsc was not reset. So clear it before attempting GMU boot.」）
- 我们成功那次的日志里恰好有 `dagu-cp: gbif_halt <- 0 (0x3c45)`（`plans/GPU/GPU-STATUS.md` §2.4）**在 `tsb` 之前**；
- 后来这段被注释掉了（`DaguGpuSmmuProbe.cpp:3067-3071`，理由是"GX 上电后清会让 GPU 打未编程的 SMMU"）；
- ⇒ **两次运行的差别正好落在这里**，且 halt 的语义就是"stall 而不是 fault"，与"静默重启"完全吻合。
**正确修法（不是二选一）**：把 `GBIF_HALT <- 0` 移到**我们自己的 GMU 冷启动最开始**（`CM3_SYSRESET <- 0` 之前，GX 还关着的时候），与厂商顺序一致；**不要**在 GX 上电后清。
**第一个动作**：在冷启动入口读一次 `0x3c45` 与 `0x3c46`（`GBIF_HALT_ACK`），确认 halt 位是否本来就断言着。

**C3（中等）：SECVID 块在未配置/未上电状态下被访问**。
`_set_secvid()` 只在 `device->mmu.secured` 时配这四个寄存器（`adreno.c:1989-1999`），`enable_64bit()` 才写 `TSB_ADDR_MODE_CNTL=1`（`adreno_a6xx.c:227`）。我们在 hw_init 之前读一个"永远没被配置过的 Secure Video 块"。
**第一动作**：换成先读 `RBBM_STATUS(0x210)`（非 SECVID）验证"GPU 主体能不能读"，再读 `tsb`。若 `rbbm` 能读而 `tsb` 挂，问题就锁定在 SECVID 块，而不是整条 AHB。

**C4（弱）：AHB fence range 未登记**。
`AHB_FENCE_RANGE_0 <- 0x80A008A0` 是 `fw_start` 的前置（`:1103-1104`）。如果我们的冷启动没写它，fence 的 ALLOW/CLOSE 行为可能不按预期生效。
**第一动作**：冷启动日志里打印 `0x24C44` 的读回值。

**C5（弱）：越界/错窗访问**。`gmu_core_regread` 有越界保护（§7.1-8），我们的 `Read32` **没有**。`tsb` 读的是 GPU 窗（`kWinGpu`, `0x3E00C`），在 `0x40000` 窗口内 ⇒ 不像越界，但值得在一次启动里把 `kWinGpu` 的实际映射长度打印出来。

### 7.4 建议的「最小安全序列」（读任何 GPU CSR 之前）

```
1. 确认 CX on      : GPU_CC_CX_GDSCR(0x1006C).bit31 == 1
2. 确认时钟        : 0x1120/0x1124 CBCR 的 bit31==0 且 bit0==1
3. 确认 GBIF 未 halt: 0x3C45 == 0（若不为 0，只在 GMU 复位前清）
4. 确认 GX on      : 0x14340 的 bit6==0 && bit7==0
5. 置 keepalive    : 0x1430C <- 1
6. fence ALLOW     : 0x24C40 <- 0 ; wmb ; 回读 0x24C40 与 0x24C4C
7. 才允许读 0x3E000..0x3E00C / 0x210 / 0x800.. 这些 GPU 窗寄存器
```

**反例（我们踩过的两条，都来自厂商注释而不是猜测）**：
- 不要在 GX 上电后清 `GBIF_HALT` ⇒ 让 GPU 把交易打向未编程的 SMMU（`plans/GPU/GPU-STATUS.md` §5 #1）；
- 不要在 fence 关闭时读 GMU/GX 寄存器 ⇒ AHB 事务不返回（`:1669` 的注释与 §4 的实测）。

---

## 8. 与官方 A740 栈的差距评估（差多少，不是怎么写）

官方栈的定位先摆清楚：`UniXNU/docs/porting/gpu.md` 第 1 节要求「**For another GPU generation, implement the matching kernel backend and compiler support before selecting its frontend**」，而 `docs/drivers/adreno-firmware.md` 的 State 一栏只有一句 **"Used by Adreno740."** —— 官方所有 GPU 组件（Adreno740 / AdrenoFirmware / AdrenoPM4 / AdrenoMetal）都是**为 A740 写死的**。

### 8.1 逐维度差异表

| 维度 | A650（我们） | A740/A750（官方栈） | 差距性质 | 风险 |
|---|---|---|---|---|
| **GMU 固件** | `a650_gmu.bin`，**41548 B**（我们嵌入的那份）；`gmu_major=2`、`gmu_minor=0`（`adreno-gpulist.h:1262-1263`） | `gmu_gen70200.bin`（`docs/porting/gpu.md:46`、`scripts/data/adreno-inputs.json:113`）；A750 是 `gmu_gen70900.bin`（`nx769j-xwsjjctz.toml:329`） | **不同镜像，不同 gen 号**；加载器（TCM 块解析，`:1199-1223`）同构，可复用 | 低（加载器通用） |
| **HFI** | 我们实测 `fw_version=0x20010008` ⇒ **major 2**，走 v2 路径（`kgsl_hfi.c:748`）；一次启动 8~10 条消息全 ack（§6.3） | A740 的 HFI 版本 **`待验证`**（官方文档没写版本号，只能从固件二进制里取） | **协议族相同、消息编号相同**（`H2F_MSG_*` 是 Adreno 通用枚举），差在 payload 布局与 feature 集 | 中（报文布局要逐条对齐） |
| **寄存器** | `a650_hwcg_regs`（`adreno-gpulist.h:1169`）、`a620_protected_regs`、`prim_fifo_threshold=0x00300000`、`gmem=0x120000`、`hang_detect_cycles=0x3ffff` | A740 的 `hwcg`/`pwrup_reglist` 是另一套 | **官方 `derive-a740-hwinit.py` / `derive-a740-pwrup.py` 硬编码 `A7XX`**，且寄存器清单里混有 A7XX-only 符号（`plan-gpu-a650.md` §1.2 已核实：会 `raise SystemExit('missing '+name)`） | **中高**：必须新建 `derive-a650-*.py`，但**会确定性失败并打印缺哪个符号**（可定位，不是黑盒） |
| **CP 微码** | `a650_sqe.fw`，**31632 B**（我们嵌入的那份） | `a740_sqe.fw`；A750 是 85360 B，`Adreno740` 预留 77824 B（`nx769j-xwsjjctt.toml:332`，靠 `gen70900-sqe-size.patch` 提到 `0x16000`） | **微码完全不同，尺寸差 2–3 倍**；驱动的 `GpuSqeBytes` 常量必须按 A650 重取 | 低（常量级） |
| **PM4 / ring** | `CP_RB_CNTL` 带 `NO_UPDATE`（`0x20c`）；提交前 **6 dword prologue**（`CACHE_INVALIDATE 0x31`、`PC_CCU_INVALIDATE_DEPTH 0x18`、`_COLOR 0x19`）；fence 用 `CACHE_FLUSH_TS(0x04)` 的 IRQ 位；**没有 BV-thread framed fence**；`CP_ME_INIT` 是**单条 8 dword（opcode 0x2f）**，**没有 `CP_THREAD_CONTROL`、没有上电寄存器列表** | A7XX 是 BV-thread 框架 fence + `CP_THREAD_CONTROL` + 上电寄存器列表 | **这是最大的实质差距**（`alioth.toml:349` 逐条给了 kernel citation）。同一条记录还给出**反例代价**：直接用 parity 分支的 A7XX 路径去跑 A6xx，会「把 hang 变成 `the fence never came`」 | **高** |
| **中断掩码** | `A6XX_INT_MASK = 0x03d0e242`（11 项之和，逐项取自 `a6xx.xml.h`） | A7XX = `0x33d283c2` | 写错会掩掉 `CP_IB1/CP_IB2`（`alioth.toml:349`） | 中（数值可查，但错了症状很隐蔽） |
| **SMMU** | SMMUv2 4 KiB + **EXIDS**（`S2CR` bit10 有效，`SMR` bit31 RES0） | `ArmSmmu4K` 同族 | **官方 `ArmSmmu4K` 可复用**（alioth 就用它，且已修过 idle-slot 编码问题 `alioth.toml:336-337`） | 低–中（要确认 EXIDS 支持） |
| **电源结构** | CX/GX/SPTPRAC 三个 GDSCR + RSCC 四路 TCS + IFPC；RSCC 窗口在 `kgsl-3d0` 节点上（§4.2、§5.4） | SM8550 的域划分不同；`Sm8550Platform` 提供 GMU 操作与 cmd-db | **板级 vote 表要换**（八档 DCVS + 带宽表，`ComputePerformance`） | 中 |
| **用户态前端** | 与 GPU gen 无关，只与 OS ABI 有关 | — | alioth 已证明 A650 + `AdrenoMetal` + Turnip 可用（`alioth.toml:304,344-346`） | 低（前提是内核后端先通） |
| **可维护性** | `drivers/Adreno650` 是 alioth 的 **fork，明确不可上游**，两个本地提交只在那台机器可复现（`alioth.toml:330`） | 官方组件可上游 | **这不是技术差距，是工程债** | **高**（长期看等于自己养一个驱动） |

### 8.2 工作量估计（诚实版）

| 阶段 | 目标 | 估计 | 依据 |
|---|---|---|---|
| **S0** | GMU 冷启动 + HFI + GX 上电（只读验证） | **已完成**（真机稳定复现，`plans/GPU/GPU-STATUS.md` §2） | — |
| **S1** | GX 上电后能安全读 GPU CSR（`tsb`/`rbbm`） | **0.5–1 天**：按 §7.2/§7.3 补 fence + 把 GBIF 清到冷启动前 | 两次运行已给出对比证据 |
| **S2** | CP 起来（ring + SQE + `CP_ME_INIT`），跑一个 `CP_MEM_WRITE` 并回读标记 | **3–7 天**：主要花在 EXIDS 流表、SQE 装载、`CP_ME_INIT` 报文 | alioth 在同样的事上留下了完整行号（`alioth.toml:334-346`） |
| **S3** | 用户态能 open 一个 GPU service 并提交 IB | **1–2 周**：需要在 XNU 侧重建 `NativeAdrenoPublish` 那套（A650 fork 里有，但要和 21H461 的 ABI 对齐） | alioth 的 `:344-352` 与 `:351`（clientClose 卡在第 35 步）说明这类问题很碎 |
| **S4** | GPU 合成（Metal render pass 上屏） | **数周且不确定**：A750 上都还有 CCU flush hang（`nx769j-xwsjjctz.toml:332` 的 KNOWN ISSUE），A650 fork 的 `:329` 也仍有 FSR 0x400 未解释 | — |

### 8.3 结论（不是"怎么写"，是"差多少"）

1. **对「出桌面」：差距是无限大且无意义的** —— 桌面不需要 GPU（§2）。任何"先做 GPU 再出桌面"的排序都是错的。
2. **对「要 GPU」：不是从零开始，也不是照抄**。最省力的路径是 **alioth 的 A650 fork + `A650Gmu` kit**（同 chipid `0x06050002`、同寄存器块、GPU 区 `device-verified`），代价是**接受一个不可上游的驱动**。
3. **绝对不能走的路径**：把官方 `Adreno740` 的 parity/A7XX 路径参数化后直接套 A650。`alioth.toml:349` 已经用 kernel citation 证明了后果（ring framing/CP start/中断掩码三处都要 A6xx 变体，否则 hang 变 fence 永不来）。
4. **可以白拿的部分**：`ArmSmmu4K`（SMMU）、`AdrenoMetal`/Turnip 前端、`AdrenoFirmware` 的装载器结构、`GopFramebuffer` 的显示侧。

---

## 9. 未解问题清单

> 分三类：**厂商 kernel 未包含** / **需真机验证** / **有歧义**。

### 9.1 厂商 kernel 未包含（在 `drivers/gpu/msm` 里查不到）

| # | 问题 |
|---|---|
| U1 | **板级 DTS**：快照里 `arch/arm64/boot/dts/` 没有 vendor GPU 节点（`kgsl-3d0`/`gmu`/`kgsl-smmu` 全找不到）⇒ gdsc regulator 名、`qcom,gpu-quirk-*` 完整清单、GMU idle level、`pdc_in_aop` 的实际配置**都只能从真机 DT 或下游树取**。 |
| U2 | **非 secure 模式下读 `RBBM_SECVID_TSB_*` 是否安全**：`_set_secvid()`（`adreno.c:1983-2003`）只在 secured 时配置它们，但厂商代码里**没有**「非 secure 时不要读」的断言。无法从源码判定。 |
| U3 | **`RBBM_STATUS` 的完整位定义**：`a6xx_reg.h:124` 只给偏移 `0x210`，没有位域。`0x1=idle`、`0x00800005=busy` 来自实测与别的板记录，属于经验值。 |
| U4 | **HFI v2 的 payload 结构定义**在哪里生成：`struct hfi_gx_bw_perf_vote_cmd`、`hfi_prep_slumber_cmd` 的定义文件在快照里**没有独立头文件**（应在 `include/uapi/.../kgsl_hfi.h` 或 ABI 头中），需要另找。 |
| U5 | **`a650_gmu.bin` 的 HFI 子版本**：我们只测到 `0x20010008`（major 2, minor 0x0100?），它与 A740 固件的版本对应关系**未取到**。 |

### 9.2 需真机验证

| # | 问题 | 验证方式 |
|---|---|---|
| U6 | **fence 与 GBIF 谁是 `tsb` 挂死的直接原因** | 一次启动同时打印：冷启动前的 `GBIF_HALT/ACK`、GX 上电后的 `fence ctrl/status`、以及 `tsb` 前的 fence 重写回读值（§7.3-C1/C2） |
| U7 | **`fw_start` 的 `AHB_FENCE_RANGE_0` 我们的冷启动有没有写** | 冷启动日志打印 `0x24C44` 读回，期望 `0x80A008A0` |
| U8 | **A650 上 `oob_boot_slumber` 是否真的返回 `-EINVAL`** | 我们三次 OOB 全超时，**不是 `-EINVAL`** —— 说明我们没走 vendor 的 `a6xx_gmu_oob_set` 实现，而是自己照编码写寄存器。**这一条要在文档层面说清：我们不是"调了 vendor 函数被拒"，而是"照着一套编码手写了寄存器，而 A650 的正确做法根本不在这条路上"。** |
| U9 | **`pwr=0x00000000` 是否等价于「GX 真的在」** | 厂商的判据是 `SPTPRAC_PWR_CLK_STATUS` 的 bit6/bit7（§4.2），我们读到 0；但**未与 keepalive 联测**（keepalive 写入后 GX 会不会被固件收回，需要第二次读同一寄存器确认） |
| U10 | **RSCC 是否真在 `0x3de0000`** | 我们的探针从未读过 RSCC 的 TCS 状态；读一次 `TCS0_DRV0_STATUS.bit0` 即可确认（§5.4） |
| U11 | **`sptprac before/after` 都是 0 是否说明 SPTPRAC 已在** | 需要一次 SPTPRAC 掉电态采样做对照（否则分不清"本来就在"和"读错了寄存器"） |

### 9.3 有歧义

| # | 歧义 |
|---|---|
| U12 | **`PDC` 的两段窗口 vs catalog 的 `pdc_in_aop=true`**（`adreno-gpulist.h:1243,1272`）：catalog 说 PDC 在 AOP 里，但我们的 DT 给了独立的两段 PDC 窗口（`0x0b290000`/`0x0b490000`）。到底是"两套都有"还是"catalog 字段对 A650 不适用"，**待验证**。 |
| U13 | **`gfx_rail_on` 与 `gmu_dcvs_set` 的边界**：`gfx_rail_on` 只在 `QUIRK_HFI_USE_REG` 时被调用（`:1144`），但 `gfx_rail_on` 自己**不做任何 quirk 判断**就直接 `oob_set(oob_boot_slumber)`。若某块 A650 的 DT 带了该 quirk，就会走进必然失败的路径 —— 这看起来是**厂商代码自身的边界缺陷**，不是我们的理解问题。 |
| U14 | **`gmu_core_regread` 对越界只 WARN 不返回错误**（`kgsl_gmu_core.c:204-206`）：「读失败」和「读到 0」在日志上不可区分。我们的 `Read32` 更糟（完全没有边界检查）。 |
| U15 | **§6.6 简报与源码的分支标签相反**（已在 §6.6 更正）。结论（A650 不走 OOB 门）不受影响，但**任何按简报复述的内部材料都要一起改**，否则后人会去找一个不存在的"A630 编码"。 |

---

## 10. 本文的证据边界（一句话）

- 源码依据全部来自 **Windows 只读快照** `mirror/Xiaomi_Kernel_OpenSource/drivers/gpu/msm/`（厂商 SM8250 kernel）；**Mac `/tmp/dagu-oss` 本次不存在**（§9.1-U1 的实际影响：无法交叉核对行号是否与另一份 sparse clone 一致）。
- 实测依据来自 **dagu 真机 msgbuf**（`plans/GPU/GPU-STATUS.md` §2–§4）与 **device-records**（nx769j / alioth 同族板）。
- **本文没有新增任何真机实验**；所有"待验证"项都是下一次上机要做的动作，已按顺序标好。

---

## 11. 2026-11-21 实测：前置条件全满足仍死机（GBIF / fence 双双被否）

> 本节是 §7.3 的判决书：C1（fence）与 C2（GBIF）**都被干净否掉**。以下为一次真机启动的唯一记录（屏幕日志，机器随后死机，无 panic 落盘）。
> 镜像：`boot.img` sha256 `60ea96a3…`，kernel `f8cfd0d0…`，boot-args `dagu-gpu-power=6 dagu-gmu=2 dagu-gmu-hfi=1`。

### 11.1 原始日志（按屏幕记录整理，逐条对应 §7.3 的候选编号）

```
dagu-hfi: id=1  (fw_ver)             -> success ack[0]=0x20010008
dagu-hfi: id=4  (performance)        -> success
dagu-hfi: id=3  (bandwidth)          -> success
dagu-hfi: id=11 (feature_ecp)        -> success
dagu-hfi: id=11 (feature_clocks_on)  -> success
dagu-hfi: id=11 (feature_bus_on)     -> success
dagu-hfi: id=11 (feature_rail_on)    -> success
dagu-hfi: id=14 (core_start)         -> success
dagu-hfi: id=10 (start)              -> success
dagu-hfi: id=30 (gx_bw_perf_vote)    -> success
dagu-hfi: oob attempt 0 req=BIT(22) ack=BIT(30) TIMEOUT
dagu-hfi: oob attempt 1 req=BIT(16) ack=BIT(24) TIMEOUT
dagu-hfi: oob attempt 2 req=BIT(30) ack=BIT(31) TIMEOUT
dagu-hfi: fence allow: ctrl=0x00000000 status=0x00000000
dagu-hfi: gx_gdscr=0xf8222800 (pwr_on=1) sptprac_pwr_clk=0x00000000
dagu-cp: gx_on=1 pwr=0x00000000 gpu_window=1 cx_gdscr=0xf8222800(cx_on=1) gbif_halt=0x00000000 ack=0x00000003
dagu-cp: keepalive=1 -> 0x00000001
dagu-cp: sptprac before=0x00000000
        ← 之后无任何输出，整机死机（挂点＝随后那四个 tsb 寄存器的读）
```

### 11.2 逐条对照 §7.1 清单：**全部满足**

| # | §7 条件 | 期望 | 实测 | 判定 |
|---|---|---|---|---|
| 1 | AHB fence ALLOW | `ctrl=0`、`status=0` | `0x00000000 / 0x00000000` | ✅ |
| 2 | GX 在 | `SPTPRAC_PWR_CLK_STATUS` bit6/bit7 = 0 | `pwr=0x00000000` | ✅ |
| 3 | CX 在 | `CX_GDSCR.bit31 = 1` | `cx_gdscr=0xf8222800`，bit31=1 | ✅ |
| 4 | SPTPRAC | bit2/bit4 = 0 | `0x00000000` | ✅ |
| 5 | 时钟 | CBCR bit31=0、bit0=1 | boot 前置检查已过（`:3572-3589`） | ✅ |
| 6 | GBIF 未 halt | `GBIF_HALT = 0` | `0x00000000`，`HALT_ACK=0x00000003` | ✅ |
| 7 | keepalive | 写 1 并回读 1 | `1 -> 0x00000001` | ✅ |
| 8 | HFI 就绪 | 全链 ack | 10 条全 success | ✅ |

⇒ **§7.3 的两条主嫌疑同时出局**：fence 不是"没打开"，GBIF 也不是"没清"——两者都按厂商写法写了、读回了，然后照样死。

### 11.3 OOB 门的现场实证（补强 §6.6）

三次 attempt 覆盖了三种已知编码，**全部 TIMEOUT**：
- `22/30` = upstream 的 `GMU_OOB_BOOT_SLUMBER`（`drm/msm a6xx_gmu.h:136-138`）
- `16/24` = vendor 的 a630/a615 分支编码（`adreno_a6xx_gmu.c:616-617`）
- `30/31` = vendor 通用分支 `req=0` 的情形（`:607-608`）

配合源码结论（`oob_boot_slumber=6` 在 A650 的通用分支被 `req>=6` 直接 `-EINVAL`，§6.6）⇒ **A650 的 GX 上电只能走 HFI**，`id=30 success` 也已经证明它有效。**OOB 这条路可以永久关闭**，不必再试。

### 11.4 结论与下一步（GPU 线再次暂停）

**结论：GBIF 与 fence 都不是原因**。挂点固定在「GX 上电后、HFI 全链就绪后的第一条 GPU 主体 CSR 读」，即 `RBBM_SECVID_TSB_*` 四连读（`0xF800..0xF803`，`DaguGpuSmmuProbe.cpp:3105-3116`）。

剩余候选（按可能性排序）：

1. **`tsb` 读本身**（新增首嫌）。`RBBM_SECVID_*` 属于 Secure Video 块；非 secured 启动下厂商只在 `device->mmu.secured` 时才配置它（`adreno.c:1983-2003`），而 `TSB_ADDR_MODE_CNTL=1` 要等 `a6xx_enable_64bit()`（`adreno_a6xx.c:227`）在 hw_init 里才写。——**在 hw_init 之前读一个从未配置的 SECVID 块，可能根本不响应。**
   **下次上机第一个实验**：把第一条 CSR 读换成 `RBBM_STATUS(0x210)`（非 SECVID）。若 `rbbm` 能读而 `tsb` 死，问题锁定 SECVID 块；若 `rbbm` 也死，问题在 AHB/供电之外的第二重闸。
2. **更下游**：CP/ring/PM4 尚未初始化时访问 GPU 地址空间（FIFO/UCHE 未编程），第一次真正的总线事务就停在未就绪的访存路径上。
3. **AO 域故障位**：`AO_HOST_INTERRUPT_STATUS`（`0x24C14`）若带 fault 位，说明 GMU 侧已经记录了问题——这一项我们从未打印过。

**操作纪律（本轮已执行）**：
- 三个 boot-arg（`dagu-gpu-power=6`、`dagu-gmu=2`、`dagu-gmu-hfi=1`）已从 `board.toml` 撤掉，`kernel_args` 回到 **19 条**；镜像恢复为不碰 GPU 的安全配置。
- **代码保留**（`DaguGpuSmmuProbe.cpp` 的 A/B/C 改动仍在仓库里，全部由 boot-arg 门控，默认不执行）——它们是下次调查的现成工具，删掉只会重写一遍。
- GPU 线回到"暂停"。下次开机**只做 §11.4-1 这一个实验**，不要再叠加变量。

---

## 12. 2026-11-21 收尾：`tsb` 四读已删除（来源查明：野引用，非移植依据）

§11.4 把「`tsb` 读本身」列为首嫌，并给了下次上机的实验。**这一节推翻那个实验的前提**：`tsb` 那四读根本不该存在。

### 12.1 来源：`6dcf57a`，引用了一个从不存在的目录

- 提交 `6dcf57a`（2026-11-20 00:29:44 +0800，`feat(gpu): clear GBIF halt before touching GPU registers, as _adreno_start does`，单文件 +26 行）加入了这四读。
- 代码注释原文（删除前 `DaguGpuSmmuProbe.cpp:3079`）：
  > "Clear it, then touch the four TSB registers **nabu** reads first."
- **`drivers/NabuAdreno/` 我们从来没有过。** 三处都查过，均不存在：
  | 位置 | 结果 |
  |---|---|
  | Mac 工作区 `UniXNU-dagu/drivers/` | 无 `NabuAdreno*`；`find -name 'NativeAdrenoA6xxPower*'` 无结果 |
  | Windows 镜像 `mirror/refs/` | 无 |
  | Mac `refs/`（只有 `UniXNU-sm8250-common`） | 无；`grep -rl NabuAdreno refs/` 无结果 |

  所以那是一条**野引用**：既不是移植来源，也无法核对。写注释时引用一个不在树里的文件，等于把"我猜的"伪装成"有出处"。

### 12.2 参考 kit 里 GPU 块到底怎么访问

对 `refs/UniXNU-sm8250-common/kits/` 全量枚举窗口使用（`grep -rn A650GpuWinGpu`）：

- **GPU 块（`A650GpuWinGpu`，基址 `0x3d00000`）全仓库只有一处读**：
  `A650GmuPower.c:295` —`RBBM_STATUS`，偏移 `0x210*4 = 0x840`（`A650GmuPower.h:102`）。
  前置门禁（`A650GmuPower.c:291-293`）：`CX GDSCR bit31` **且** `GX GDSCR bit31`，缺一即 `A650GpuSkippedPrereq`，**根本不读**。
- 其余全部访问都是 `A650GpuWinGpucc`（基址 `0x3d90000`，时钟控制器），**不是 GPU 主体**。
- **`tsb` / `RBBM_SECVID` / `TSBR` 命中 0。**

### 12.3 GX 路径本身不读任何 GPU CSR

`A650GmuPowerGx`（`A650Gmu.c:354-379`）全程只碰 GMU 窗口：

| 步骤 | 寄存器 | 窗口 |
|---|---|---|
| 读 | `SPTPRAC_PWR_CLK_STATUS`(0x50d0→0x14340) | GMU |
| HFI msg 30 | `GX_BW_PERF_VOTE` | HFI 队列 |
| 写 | `HOST2GMU_INTR_SET` bit30 | GMU |
| 轮询 | `GMU2HOST_INTR_INFO` bit31 | GMU |
| 终判 | `SPTPRAC_PWR_CLK_STATUS` 的 bit6/bit7 | GMU |

**终点就是 `gx_on`**（`A650Gmu.c:376`：`r->gx_on = status == Success && !(gx_after & GX_OFF_BITS)`）。
参考实现认为"GX 上电成功"本身就是可交付的终点，不需要再用 GPU 寄存器证明。

### 12.4 结论与已执行动作

**结论：GX 上电之后读任意 GPU 主体 CSR，都是我们自己加的探险，没有任何参考依据。**

- §11.4 的"C1：下次上机把第一条 CSR 读换成 `RBBM_STATUS`"实验**不要再按原样做** ——
  它是建立在"我们有一个有依据的 CSR 读序列"这个错误前提上的。若将来确需验证 GPU 空间可达性，
  **唯一有据的读是 `RBBM_STATUS`(0x210*4)**（`A650GmuPower.c:295`，门禁 CX∧GX），且归 P5 处理。
- **`accepted` 不变**（第三次实测同样是"前置条件全过、读 CSR 即挂"，不改变任何已接受的判定）。
- **机器安全优先**：`kernel_args` 保持 **19 条**，三个 `dagu-` 开关不再默认开启，探针默认不执行。

**已执行（仅删除，未新增）**：
- `DaguGpuSmmuProbe.cpp` 中四次 `tsb` 读（`Read32(kWinGpu, 0xf800u..0xf803u)`）整段删除，原位留注释说明来源与依据缺失。
- 探针的接受终点改为上面那次 GX 上电确认（`gx_on`），不再以任何 GPU 寄存器值作为成功判据。
- `board.toml` 与 HEAD 一致，无 diff。

**GPU 线到此为止。** 下一步是 **CP/ring（P5）**，不是继续在读寄存器这条路上试。

---

## 13. 2026-11-21 夜：死机点终于前进（`rbbm_status` 读到、SMMU 映射全对）

这一节记录的是**第一次越过历史卡点**的实测。之前每一次都死在"GX 上电后读第一条 GPU CSR"，
这一次不但读到了，还一路走到了 SMMU context bank ready —— 然后才死机。**死机点变了**，
这是本轮最重要的结论。

### 13.1 真机实到（按日志顺序）

```
oob acked after 1 polls                                    ← 新现象，见 §13.3
rbbm_status=0x00000001                                     ← 第一次读到 GPU CSR 且不挂
rb_base=0x60030000 rb_cntl=0x0000002c sqe_base=0x60050000 apriv=0x000006e…
build success ranges=3 root=0xd3af9000 table_pages=3 leaf_pages=17 start_level=1
  range[0] lova=0x60030000 -> pa=0xd3ae9000 bytes=0x8000
  range[1] lova=0x60040000 -> pa=0xd29f7000 bytes=0x1000
  range[2] lova=0x60050000 -> pa=0xd3af1000 bytes=0x1000
program success phase=5 writes=13 enabled=1 tlb_sync=1 fault=0x00000000 sctlr=0x00000167
gfsr=0x00000000 after program
leaf walk lova=0x60030000 levels=3 pa=0xd3ae9000 want=0xd3ae9000 -> mapped
gpu context bank 2 ready ttbr0=0x00010000d3af9000
→ 然后死机
```

### 13.2 死亡点已从"读第一个 CSR"推进到"context bank ready 之后"

| 里程碑 | 之前 | 本次 |
|---|---|---|
| OOB 门握手 | 三次全 **TIMEOUT** | **acked after 1 polls** |
| 第一条 GPU CSR（`rbbm_status`） | 读即挂 | **读到 `0x00000001`** |
| CP 寄存器落值（rb_base/rb_cntl/sqe_base/apriv） | 未到达 | **读到且非零** |
| SMMU 建表 | 未到达 | `build success ranges=3` |
| SMMU 编程 | 未到达 | `program success phase=5 writes=13 enabled=1 tlb_sync=1` |
| 地址回翻译 | 未到达 | `leaf walk … -> mapped`（3 级页表，PA 一致） |
| context bank | 未到达 | `gpu context bank 2 ready` |
| **死机点** | **第一条 GPU CSR** | **`context bank ready` 之后** |

**累计排除（每一条都有真机证据，不再是假设）**：

1. **OOB 门** —— 以前三次 TIMEOUT，这次 1 次轮询就 ack。门本身没问题（§13.3）。
2. **fence** —— `fence allow: ctrl=0x00000000 status=0x00000000`，ALLOW 生效且能回读。
3. **GBIF** —— `gbif_halt=0 ack=0x3`，halt 已清、ack 已确认。
4. **CX 供电** —— `cx_on=1`（`gpu_cx_gdscr` bit31）。
5. **`tsb` 读本身** —— 已整段删除（§12）。现在证明它既不必要也不是原因：
   同一路径下 `rbbm_status` 能读，说明 GPU CSR 通路通了。
6. **SMMU 映射正确性** —— `fault=0x00000000`、`gfsr=0x00000000`、`sctlr=0x00000167`、
   `leaf walk -> mapped` 且 PA 与表里一致。**SMMU 这一层是对的。**

### 13.3 `oob acked` 是新现象 —— 是什么改动让它通的？

**之前三次都是 TIMEOUT，这一轮第一次 ack。** 本轮与那三次之间，`GmuHfiStartup` 里
只有两处数据来源变了（都在 OOB 之前发出）：

| 消息 | 之前 | 现在 |
|---|---|---|
| `id=4 performance` | 八档共用**一个 flat vote**（`AopDbArcVote(...,64)`） | 逐档由 `AdrenoHfiArcVotes` 从 cmd-db 的 gfx/mx corner 表算出（`corner<<16\|sidx<<8\|pidx`） |
| `id=3 bandwidth` | `bwTable[0]=1`，**cnoc_count=0、ddr_count=0、0 条命令** | cnoc_count=1（`CN0`）、ddr_count=3（`MC0/SH0/ACV`）、wait mask 1、命令字 `0x40000000` |

**最可能的因果**：那张"只有档数、零命令"的带宽表在协议上是**残缺**的 —— GMU 回了 success，
但没有据此把 OOB ack 武装起来；补上真实的 DDR/CNOC 命令后，OOB 门才第一次应答。
其次是 performance 从 flat vote 改为逐档 corner。

**这是假设，未证实。** 判定实验（一次一个变量）：**只回退 bandwidth 的填充**、保留逐档
performance，再上机看 OOB 是否退回 TIMEOUT。若退回，因果坐实。

⚠️ 另需从完整日志确认：ack 是**哪个 door** 开的。我们的 `GmuOobGpuSet` 依次试
`22/30 → 16/24 → 30/31`，日志里有 `oob attempt %u req=BIT(%u) ack=BIT(%u)` 行；
上面这段摘录只保留了 `acked after 1 polls`，把 req/ack 位号补上才能定论。

### 13.4 下一个要查的：`context bank ready` 之后的下一步是什么

死机点已经落在 SMMU 就绪**之后**，所以问题不再是"能不能访问 GPU"，而是"访问了哪些还没准备好的东西"。
按 Linux/厂商顺序，`a6xx_gpu` 在 context bank 之后紧接着做的是：

1. **CP 启动的收尾** —— `rb_base/rb_cntl/sqe_base/apriv` 已落值（日志可见），
   但 `CP_SQE_CNTL` 的 `SQE_HALT` 是否已清、`CP_ME_INIT` 是否已发，日志未显示。
2. **microcode** —— `a650_sqe.fw` / `a650_sqe_me.fw` 是否已正确写入并被 CP 取到；
   取指失败时 CP 会挂总线，症状与本次一致。
3. **PM4 ring kick** —— 第一次真正的 ring 提交（`CP_RB_WPTR` 推进）会触发 CP 访存，
   这时才第一次真正用到刚建好的页表。
4. **UCHE/FIFO 等 3D 块** —— 若在它们未编程时访问其地址空间，第一次总线事务就会停住。

**因此下一步不是继续读寄存器弄清楚"哪里挂了"，而是把 CP 侧的状态补齐再打印**：
`CP_SQE_CNTL`、`CP_STATUS`（含 `CP_STATUS_1` 的 CP 内部状态）、`CP_ME_CNTL`、
以及 ring 的 `rptr/wptr` 实际值。**在拿到这些之前不要再做任何 ring kick。**

---

## 14. 2026-11-21 收尾：SM8250 平台 kit 改为本地 vendored（版本比 feed 新）

**决策**：`socs/sm8250/` 不删，保留为 kit 源码目录。

| 项 | 值 |
|---|---|
| 本地 vendored | `UniXNU-dagu/socs/sm8250/`（14 文件），来源镜像 **`a67a9bf`** |
| `feeds.toml` 钉的 soc feed | `https://github.com/FFT-infra/UniXNU-sm8250-common` @ **`166235ec`** |
| 差异 | 本地版**更新**，多出 `52bab45`（`feat(gpu)`：`A650GmuSetFreq`，"HFI 30 vote 单独发、不与 OOB 握手捆绑"） |

**为什么重要**：2026-11-21 真机首次出现 `oob acked after 1 polls`（此前三次全 TIMEOUT），
而 `52bab45` 改的正是 vote 与 OOB 的关系。用 feed 那个旧版会丢掉这次修复。
构建产物里 `_A650GmuSetFreq` 存在即为本地版生效的证据。

**注意**：`socs/sm8250/` 不会被框架自动采用 —— `feeds.py:273` 的本地分支要求 `--local`，
而 `components.resolve` 只保留 `components.toml` 里选中的组件（官方目录无 `Sm8250Platform`）。
所以 kit **不进 `tree/kits/`**，由 `scripts/build-dagu-a650-gmu.py` 直接从 `socs/sm8250/` 编译，
对象经 carrier 并入 `libShengUfs.a`（内核唯一 force-load 的板级归档）。

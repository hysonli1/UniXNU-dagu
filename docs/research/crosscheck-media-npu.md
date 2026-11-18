# 媒体线差异报告：音频 / 视频编解码 / NPU（独立核对版）

> 角色：独立核对，**不重写**既有计划。基线文档（Mac，权威）：
> - `UniXNU-dagu/docs/PLAN-BASE-DRIVERS.md`（§0 表行 ⑤⑥⑦、§6 GPU、§7 音频/视频/NPU）
> - `UniXNU-dagu/docs/research/media-audio-video-npu.md`（332 行，md5 `ed60033647db9b76b2ca5bef6203fe39`，与 Windows `plans/research/` 同名文件一致）
>
> 本轮取证：Mac 只读 + Windows `bootlog/` + `unixnu.com` 文档。未改 `UniXNU/`，未 commit。
> 结论强度：✅ 本机核对过；⚠️ 官方文档/设备记录（二手）；❓ 未验证。

---

## 0. 一句话结论（与既有文档的差异）

| 线 | 既有文档结论 | 本报告结论 | 差异级别 |
|---|---|---|---|
| 音频 | 可做但需自写内核侧服务；HAL 插件安装位置"未知/待验证" | **交付机制已存在且是官方工具链一等公民**（addon + bindfs 覆盖 `/System/Library/Audio/Plug-Ins/HAL`），且 17.7.11 上音频服务进程 `audiomxd` 确实在跑 | **结构性更正**（把"未知"降为"照抄 sheng 的接线"） |
| 视频 | "硬解不可行""接 Venus 短期不可行，等于再造私有 ABI""只能打桩/软解" | **半虚拟化路线已被同生态实机验证**：Apple 自己的 `AppleVideoToolboxParavirtualizationDriver` + 内核 VT host + 厂商 VPU 驱动；sheng（SM8550/iPadOS 27）已 H.264 与 HEVC 10-bit 硬解出画面 | **结论反转**（从"不可行"→"可行但 VL，且无需逆 AVDevice ABI"） |
| NPU | 不做、不阻塞 | **同意可以划掉**，补一条边界条件（换 OS profile 后需重查） | 一致，补边界 |

优先级排序（建议）：**音频 > 视频 > NPU（不做）**；且三者的**共同前置**是第 3 节的 P0（addon 交付链）。

---

## 1. 与既有文档冲突之处

### 1.1 视频「硬解不可行 / 需再造私有 ABI」——冲突，不同意

**既有文档说**（`research/media-audio-video-npu.md:217-218`、`PLAN-BASE-DRIVERS.md:16,136`）：
> "让 Apple `AppleAVE2`/H9 硬解在 dagu 上工作：**不可行**"；"接 Venus 硬解：**短期不可行**（长期 XL）…AVDevice 的 external method 表闭源，等于再造一套私有 ABI"。

**我查到**（✅ 同一 Mac 工作区内的官方设备记录）：
- `UniXNU/docs/.vitepress/device-records/sheng.toml`，`area.id = "video"`，`status = "implemented"`：
  - inputs：「The VideoToolbox paravirtualization host and transport of the UniXNU board family (BSD-2-Clause-Patent), adapted to this board's decoder device.」
  - configuration：「VideoToolbox finds `AppleVideoToolboxParavirtualizationDriver` and sends its decoder sessions to the kernel host (`drivers/QcomIris/kernel/VtHost.cpp`), which decodes on the iris decoder device (`IrisMedia.cpp`).」
  - findings（实机）：「On macOS 27.3 the VPU powers on, loads its firmware and decodes H.264: a 1280x720 clip of 60 frames returned 60 pictures through VideoToolbox.」「HEVC decodes: a 3840x2160 10-bit stream (the aerial wallpaper) plays on the desktop.」
  - limits：「No encoder is offered.」
  - paths：`drivers/QcomIris/**`、`package/VideoProbe.cpp`、`package/VideoToolboxProbe.cpp`、`package/tests/video_platform.c`、`scripts/build-qcom-iris.py`、`scripts/check-video-platform.py`、`scripts/stage-video-firmware.py`、`scripts/compare-video-probe.py`。
- `UniXNU/docs/.vitepress/device-recipes...`（同目录 `sheng-chrndianjidakai-collab.toml` findings）：「The boot image gains about 120 KiB of kernel text for the VPU driver and the VideoToolbox host. The host's encoder half is compiled out, since the board offers a decoder alone.」
- 运行开关与日志：「`vt-paravirt=0` keeps VideoToolbox on its own codecs.」「`sheng-video=0` 关 VPU」「`log-video=1` 打印 `[video]` / `[video vt]` / `[video media]` / `[video fw]` / `[video alloc]`」「固件 `vpu30_4v.mbn` 经 `scripts/stage-video-firmware.py` 落到 Data addon 的 `firmware/`，VPU 首次上电从 `/private/var/ngpu/firmware` 加载」。

**为什么这推翻原结论**：原结论的推理前提是"必须让用户态 VT 认我们自造的 AVDevice 私有 ABI"。事实是 Apple 自带 **半虚拟化** 后端（VM 用的那条路）：guest 侧是 Apple 自己的驱动，内核侧实现 VT host + 传输，**AVDevice 私有 ABI 不需要逆向**。H9/AVE2 那条路（`ave2` 节点 + `AVE_*` 私有命令）确实不可行，但**它不是唯一的路**。

**对 dagu 的落地含义**（新增，不在原文档里）：
- dagu 的 VPU 是 **Venus**（SM8250），sheng 的是 **iris**（SM8550）。两者寄存器/HFI/固件都不同（Venus 世代更早），但**VT host + 传输层可复用**，只需新写 `QcomVenus` 设备侧（V4L2 形态的有状态解码接口）。这就是"VL"而不是"XL"的原因：**上游已给出 host 侧的完整形状**。
- 依赖链：VT host → 需要 `IOSurface`（✅ dagu 已有，`bootlog/run-data9/.../msgbuf.txt:260-261` `IOSurfaceRoot::installMemoryRegions()`）→ 呈现需要显示/GPU（属 ①③ 线，见 `PLAN-BASE-DRIVERS.md` §1）。
- 因此原表「⑥ 视频 … 风险 高：不可真正驱动；优先级 6」应改为：**风险 高但方向明确；优先级建议 5（在音频之后），且在显示线 ① 之后才谈"看起来能播"**。

### 1.2 音频 HAL 插件「安装位置未知/待验证」——冲突，已解决

**既有文档说**（`research/media-audio-video-npu.md:96,141,245`）：
> "走用户态 HAL 插件：可做，但**安装位置待验证**；iOS 的 HAL 目录在 sealed root 卷上，能否加第三方 bundle 未知"；"sealed root 上能否追加 CMClass 插件：**未知**"。

**我查到**（✅）：
- `UniXNU/scripts/build-boot-runtime.py:296-306`：请求里若有 `audio_tool`，构建器执行**设备仓库自己的**脚本产出 `ShengAudio.driver`，再用 `addon-add-dir.py` 把它以 `audio/ShengAudio.driver` 路径塞进**与 GPU 同一个 addon**（`NGPUADD2`）；非 macOS 分支的 prefix 就是 `audio`。
- `UniXNU/docs/porting/packaging.md:133`「AdrenoMetal and **the board audio HAL** are built from source; their CDHashes are…」；`:139`「GPU and **audio** updates travel in the addon and do not edit that seed.」——即"音频走 addon"是官方打包语义，不是 sheng 的私货。
- 挂载侧：`UniXNU/profiles/arch/arm64/patches/xnu/series:53` 已含 `zzy-native-gpu-addon-mount.patch`（dagu 的 arch 层，即 xnu-10063 分支也吃这份）；该 patch 里的通用挂载表在 `zzy-native-gpu-addon-mount.patch:305-320`，只挂 3 处：`/private/var/ngpu/addons`→`/System/Library/Extensions`、`daemons`→`LaunchDaemons`、`wallpaper`。
- **音频那一条是设备层补丁**：设备记录写「patches/xnu/**zzyd-sheng-audio-addon-mount.patch** mounts it over `/System/Library/Audio/Plug-Ins/HAL`」「Its CDHash joins the owner trust cache」「The audio overlay **hides** the system's plug-in directory from the audio server's listing」（故 `board.toml audio_system_plugins` 要显式把要保留的系统插件原样带一份）。

**含义**：sealed root 不需要写。dagu 要做的是**自己写一个第四挂载点的设备补丁**（照抄 `native_gpu_addon_mount` 调用形状，加 `audio`→`/System/Library/Audio/Plug-Ins/HAL`），**不碰 `UniXNU/`**（符合 AGENTS.md §2.1：设备专属 → `UniXNU-dagu/patches/xnu/`）。

### 1.3 iOS 17 音频服务进程——既有文档漏了 `audiomxd`

**既有文档说**（`:62`）："没有硬件音频时会不会崩：…**本机是否如此未验证**"；以 `mediaserverd` 为唯一音频服务。
**我查到**（✅ `bootlog/run-data9/untagged-29c3e567/msgbuf.txt`）：
- `:519` `/usr/libexec/audiomxd[96] ==> temporary-sandbox` —— **17.7.11 上 `audiomxd` 存在且被 launchd 拉起**（没有信号退出）。
- `:521` `Sandbox: audiomxd(96) deny(1) file-write-create /private/var/tmp/AudioCapture` —— 它已经在做音频捕获相关准备（被沙箱拒了写，属正常/可关注）。
- `:551` `text-fixup: BTAudioHALPlugin+0x38bec (8 bytes) applied` —— 内核的 text-fixup 已经在处治**一个 HAL 插件镜像**，说明 HAL 插件镜像在本机是被加载/改写的对象。
- 从 sheng 记录可知音频服务在 iPadOS 27 上叫 `audiomxd`；**17.7.11 上两个进程都在**（`mediaserverd` 仍在，且正是它在崩溃）。⇒ 覆盖挂载对哪个进程生效需要实测，但"目录被音频服务读取"这一点不成立不了。

### 1.4 SIGTRAP 计数与归因——数字对不上，且归因证据偏弱

**既有文档说**（`:154,239,263`）：run-data9 里 "SpringBoard 6 次、mediaserverd 3 次"；崩点"更可能是 MediaToolbox"。
**我查到**（✅ 同一文件）：`grep -c "trap=0x3c"` = **8**；其中 `mediaserverd` **4** 次（`:557,575,597,681`）、`SpringBoard` **4** 次（`:631,676,718,734`），**pc=lr=0x1b642f2ec、far=0x204a40cb0、esr=0xf2000000` 完全一致**（ISS=0 ⇒ `brk #0`，且 `bl=helper; brk` 的固定断言桩形态）。
- 反例：`fairplayd.A2` **8 次退出全是 `sig=0 code=0`**（干净退出，`:538,566,571,601,661`…），不是崩溃源。
- `:451` `IOMFB_FDR_Loader status=0x100 sig=0 code=1` —— 确认是**退出码 1**，不是信号；属显示线（`AppleMobileDispH9G`/`IOMFB` 家族不存在），不是媒体解码线。
- 归因仍**未定**：既有文档的"4 KB 对齐 slide 穷举只剩 Network.framework / MediaToolbox"是一个**假设型**结论（前提是 slide 4 KB 对齐），不能当证据。**唯一 SevereBoard+mediaserverd 同址**这一点，恰恰更像"两者共同初始化的某个共享库"（两者都链 CoreAudio/AVFoundation），音频栈同样在候选里。
- 建议的判定实验（便宜、不改功能）：把 `patches/xnu/series` 里被注释的 `dagu-trap-report.patch` / `dagu-death-report.patch` 取消注释（文件已在，`:series` 注释说 2026-11-18 stashed），并在 `dagu-death-report.patch` 里补打印 `dyld_all_image_infos.sharedCacheBaseAddress` 以**定 slide**；有 slide 才能定 image，否则任何归因都是猜。

---

## 2. 缺失但关键的点（既有文档没写或写反了）

### 2.1 三条线共同的前置 P0：addon 交付链在 dagu 上根本还没建
- `UniXNU-dagu/board.toml:106-137` 的 `[payload]` **没有 `[payload.runtime]`**，`kernel_args`（`:128-129`）**没有 `gpu-addon=1`**。
- 官方侧接好了：`UniXNU/scripts/unixnu/cli.py:14` `OPTIONAL_STEPS = ('userdata','runtime')`；`:43` `--gpu-addon FILE`；`:178-179` `runtime.prepare(...)`；`payload.py:166,213,237`（校验 `NGPUADD2`、拷成 `kernel.macho.gpuaddon`、传 `--gpu-addon`）。
- ⇒ 音频（HAL 插件）与将来的视频插件（CMClass/`VideoDecoders`）**都靠这一条链**。这比"先写 CS35L41 驱动"更前置：没有 addon 就没有"让 iOS 看见设备"的手段，只能做纯内核侧（对 iOS 17 意义有限）。**建议把它单列为 P0，放进 `PLAN-BASE-DRIVERS.md` 的依赖图**。

### 2.2 「最小可用路径」到底是哪一条（原文档给了 A1，但没对比"要不要 ADSP"）
从 sheng 实机记录可得**两级最小路径**，原文档没有这样切：
1. **L0 功放直通（无 DSP、无功放固件）**：设备记录：「The amplifiers play **ASP RX1 directly (DSP bypassed, no amplifier firmware)**: top three slot 0, bottom three slot 1, gain 18 dB, **16-bit I2S at 48 kHz from the SoC as clock master**.」＋ HAL 插件 + 覆盖挂载 ＋ **host clock 常量修正**（「CoreAudio takes the host clock to be 24 MHz…the plug-in…sets it to 19.2 MHz…without it the audio server's IO cycles ran 25 percent long」）。
   ⇒ 对 dagu：**先做 L0（I2S + 功放寄存器 + 插件 + 挂载）**，不碰 ADSP；这正是原文档 A1 的直觉，但原文档把"能不能被 iOS 看见"当未知，L0 把这块补上了。
2. **L1 完整 route（ADSP/GPR/AudioReach + SoundWire codec + 麦克风）**：原文档 A2（1–3 月）判断基本正确；补充两条硬约束：DSP 缓冲地址是「32-bit address + stream index in upper word」且必须在 4 GiB 以下；音频流走 **SMMU pass-through**（「Programming a translating SMMU context for the audio streams resets the board」）——这条对 dagu 尤其重要，因为 dagu 只有 bank1。
- 另一条 iOS 侧硬约束（原文档完全没有）：「iOS sees the plug-in device only with the **Thunderbolt transport type**: VirtualAudio makes it a driver device with one output and one input port. Built-in devices need Apple port descriptions, and a USB device needs a location the audio server does not take from a plug-in.」⇒ 自写插件必须做成"VirtualAudio + TB transport"形状，否则设备不会被采纳。

### 2.3 「软件解码是否依赖 IOAccelerator」——原文档没有正面回答
- 事实（⚠️ 来自镜像实测，见 `research` §3.3）：`/System/Library/VideoDecoders/` 只有 `AV1SW.metallib` ⇒ **Apple 侧"软件解码器"也用 Metal 做**，所以**这条软解路要 Metal**（即依赖 ③GPU→④Metal）。
- 但 VT 的软件后端本身在用户态 CMClass 里，**不需要内核 IOAccelerator 服务**；`VTIsHardwareDecodeSupported()` 是用户态函数，无硬解时自然 false，**不需要内核打桩配合**（原文档 §3.5 S3 的判断正确）。
- 结论：把"软解"当**保底**可以，但**不要再把它当主路径**——1.1 的半虚拟化硬解才是主路径，且它同样要 Metal/显示才能"看见"。

### 2.4 NPU 是否可以划掉——可以，但要写清边界
- 同意 `PLAN-BASE-DRIVERS.md` 行 ⑦ 与 `research` §4：iPad7（A10X）本身无 ANE，镜像无 ANE kext，CoreML 官方回落 CPU/GPU。
- **补充边界**：`unixnu` 支持 `ipados-26.5.2-23F84` 与 `ipados-27.0.1-24A446`（`UniXNU/profiles/os/`）；sheng 就在 27 上跑。若 dagu 将来换 profile 到 26/27，**ANE kext 会出现**（A17/M 系镜像），届时"无 ANE"的结论就未必成立，需要按新镜像重查（本次未查，❓）。
- 另：`CONFIG_XNU_SENG_PMGR`…见 2.5；NPU 即便要做（Hexagon/CDSP），也**不解决 CoreML**（后端不认），只能自研 app 直连——与原文档一致，可划掉。

### 2.5 原文档没提的电源/时钟前提
- `UniXNU-dagu/configs/dagu_defconfig:42` `CONFIG_XNU_SHENG_PMGR=n`（注释：ApplePMGRNub 从未真正编进本板）。音频/视频都要 LPASS/VPU 的时钟与电源投票；dagu 的 `[components].include`（`board.toml:13`）只有 8 个组件，**没有任何 clock/power 组件**，`UniXNU/kits/` 只有 `AdrenoFirmware/AdrenoPM4/AirNir/ArmSmmu4K/VerifiedRoot/XnuPrelink`。
- ⇒ 音频 L0 的"写寄存器没声音/总线挂死"风险（原文档 §2.7 已提）根源在此：**先把 LPASS 域时钟/供电投票做出来**，否则 L0 无从验证。

---

## 3. 新确认事实（文件路径 + 行号）

| # | 事实 | 证据位置 | 级别 |
|---|---|---|---|
| 1 | sheng = 小米平板 6S Pro（SM8550），OS profile **ipados-27.0.1-24A446**；即"高通平板跑 iPadOS 且有音频/视频实现"是同一生态的既有事实 | `UniXNU/devices.toml:4-15` | ✅ |
| 2 | 官方组件目录**没有任何音频/视频/NPU 组件**（28 个：ArmCpu/ArmDTPlatform/ArmVirtPlatform/DarwinBoot/Adreno740/AdrenoMetal/ShengUfs/ShengHidInput/ShengNovatekTouch/QcomGeniSpi/GopFramebuffer/SoftwareAES/AppleKeyStoreState/RamBlock/VirtioMmioBlock/VirtioMmioConsole/XnuPrelink/AdrenoPM4/AdrenoFirmware/ArmSmmu4K/AirNir/VerifiedRoot/Sm8550Platform/Ath12kWifi/QcaBluetooth/QcomDwc3/ShengPreflight/…） | `UniXNU/components.toml`（`grep -c '^\[\[component\]\]'` = 28） | ✅ |
| 3 | 音频 HAL 插件由**设备仓库脚本**构建，并与 GPU 插件打进**同一个 addon**；`audio_system_plugins` 里列的系统插件会从 OS 镜像原样带上 | `UniXNU/scripts/build-boot-runtime.py:296-306` | ✅ |
| 4 | 官方打包文档明说"音频更新走 addon、不动 Data seed" | `UniXNU/docs/porting/packaging.md:133,139` | ✅ |
| 5 | addon 通用挂载只有 3 处（Extensions / LaunchDaemons / wallpaper），**没有音频挂载**；音频挂载是设备层补丁 | `UniXNU/patches/xnu/zzy-native-gpu-addon-mount.patch:305-320`；`UniXNU/profiles/arch/arm64/patches/xnu/series:53` | ✅ |
| 6 | `addon-add-dir.py` 是通用的"把任意 DIR 按 PREFIX 塞进 addon"工具（不限于 GPU） | `UniXNU/scripts/addon-add-dir.py:1-3,38-45` | ✅ |
| 7 | 16.x 由 `unixnu runtime` 可选步骤驱动，payload 侧 `--gpu-addon` 校验 `NGPUADD2` 并拷 `kernel.macho.gpuaddon` | `UniXNU/scripts/unixnu/cli.py:14,43,178-179`；`payload.py:166,213,237` | ✅ |
| 8 | sheng 音频：**功放直通 ASP RX1（DSP 旁路、无功放固件）**、16-bit I2S 48 kHz、SoC 为 clock master；HAL 插件需把 CoreAudio 的 24 MHz 常量改成 19.2 MHz | `UniXNU/docs/.vitepress/device-records/sheng.toml`，`area.id="audio"` findings | ⚠️ 设备记录 |
| 9 | sheng 视频：VPU=iris@0xaa00000 + 自带 SMMU 域；VT 走 `AppleVideoToolboxParavirtualizationDriver` → `drivers/QcomIris/kernel/VtHost.cpp`；H.264/HEVC（含 4K 10-bit）实机出画面；**无编码器** | 同上，`area.id="video"`（status=implemented） | ⚠️ 设备记录 |
| 10 | VT host 是"UniXNU board family 的 BSD-2-Clause-Patent 实现"，可移植到别的 VPU 设备 | 同上，video `inputs` | ⚠️ |
| 11 | dagu 还没接 addon 链（`[payload]` 无 `[payload.runtime]`、kernel_args 无 `gpu-addon=1`） | `UniXNU-dagu/board.toml:106-137` | ✅ |
| 12 | dagu 的 `[os_overrides]` **移除了 os 层补丁序列**，只留 arch/soc/device | `UniXNU-dagu/board.toml:156-160` | ✅ |
| 13 | dagu `CONFIG_XNU_SHENG_PMGR=n`；`CONFIG_XNU_OWNER_DATA_MOUNT=y`（Data 可写，addon 落盘有条件） | `UniXNU-dagu/configs/dagu_defconfig:42,34` | ✅ |
| 14 | 17.7.11 上 `audiomxd` 在跑；`BTAudioHALPlugin` 被 text-fixup；`IOMFB_FDR_Loader` 退出码 1 | `bootlog/run-data9/untagged-29c3e567/msgbuf.txt:519,551,451` | ✅ |
| 15 | SIGTRAP 实为 8 次（4+4），pc/lr/far/esr 全同；`fairplayd.A2` 全为 `sig=0` 干净退出 | 同文件 `:557,575,597,681 / :631,676,718,734 / :538,566,571` | ✅ |
| 16 | `IOSurfaceRoot` 在本机可用（视频呈现的前提之一） | 同文件 `:260-261` | ✅ |

---

## 4. 建议的优先级与最大未知

**排序：P0 addon 交付链 → 1 音频(L0) → 2 视频（Venus+VT host 可行性验证）→ 3 音频(L1) → NPU 不做。**

| 序 | 项 | 为什么这个序 | 最大未知 |
|---|---|---|---|
| P0 | `[payload.runtime]` + `gpu-addon=1` + 第四挂载点补丁骨架 | 音频/视频**都**要"让 iOS 看见"，这条链不通就只能在裸内核里自娱自乐 | 21H461 的内核（xnu-10063 分支）上 `native_gpu_addon_mount` 的现有代码是否够用（它是 27 分支验证过的）；`gpu-addon` 文件写盘依赖 Data 卷可写（✅ 有 `_DATA_MOUNT`） |
| 1 | 音频 L0 | 实机验证过的最短出声路径；不依赖 GPU/显示；且能顺带把"音频是否参与 SIGTRAP"证伪 | ① dagu 的功放到底是 **WSA881x(SoundWire)** 还是 **CS35L41(I2S)** 主导（stock.fdt 里两者都在，`research:77-78`）；② LPASS 时基是 19.2 还是 24 MHz（决定要不要改 CoreAudio 常量）；③ 21H461 的 audio server 认不认我们挂上去的插件（本机只证实 `audiomxd` 存在） |
| 2 | 视频 | 方向已由 sheng 证明可行，但 dagu 是 **Venus**（比 iris 老一代），且要重写设备侧 | ① Venus 固件/HFI 与 iris 的差距（需要 Android 侧 `venus.mbn` + dmesg）；② 4K 会话要 150–440 MiB 内部缓冲（sheng 记录），dagu 只有 8 GiB 且 bank1 受限；③ 呈现要等 ①显示线 |
| 3 | 音频 L1 | 工作量 1–3 月，收益是麦克风/通话 | ADSP `pil_adsp_region`/GLINK/SMP2P 在 SM8250 的具体参数；音频流必须 SMMU pass-through（dagu 只有 bank1 会不会撞车） |
| — | NPU | 划掉 | 仅在换到 26/27 profile 时重查 ANE kext 是否存在 |

---

## 5. 不建议现在做的（含理由）

1. **不要在 `UniXNU/` 里加音频/视频组件**（零修改原则；且官方 `components.toml` 是全局 pin，不该为单板改）。设备侧先用 `archives` + 设备仓库脚本，等成熟再谈上游 PR。
2. **不要逆 `IOAudio2Device` / `AVDevice` 的私有 ABI**（ShengUfs 194 槽 dispatch table 的教训；且 1.1/1.2 已给出不需要逆的路径）。
3. **不要为"防崩"先写 `ave2` nub 打桩**（`research` §3.5 S1/S2）。理由：SIGTRAP 归因未定（§1.4），若崩点其实在音频/共享框架，这个 nub 白写；而半虚拟化硬解路线一旦成立，打桩反成负资产。**先定 slide/定 image（取消注释两个已存在的 diag patch），再决定**。
4. **不要一上来做 ADSP/audioreach**（L0 已能出声；ADSP 会把 SMMU/GLINK/SMP2P/固件签名一次全引入，失败面太大）。
5. **不要碰 `dts/dagu.dts`** 加音频/视频节点（AGENTS.md：该文件只放内存节点，UFS 节点一加就冻死）——寄存器基址走驱动内常量 + 构建期生成，与 `build-sheng-ufs-dagu.py` 同法。
6. **不要指望 Venus 编码**：sheng 的 VT host 都「encoder half is compiled out」。任何"录像/转码"需求现在都不该排期。

---

## 6. 给 lead 的三条行动建议（最小验证成本）

1. **今天就能做**：把 `patches/xnu/series` 里 stashed 的 `dagu-trap-report.patch` / `dagu-death-report.patch` 取消注释重建内核，取 `pc` 与 `sharedCacheBaseAddress` ⇒ 定 slide ⇒ 定 image。这一步决定音频/视频谁先做（若崩在音频栈，音频优先级再提一档）。
2. **顺手核实**：`grep` stock.fdt 取 `sound` 节点的 `audio-routing` / `qcom,model`，确认两路功放谁接到 ASP RX1；同时取 LPASS 时基。这两条决定 L0 的寄存器序列对不对。
3. **P0 试点**：只把 `[payload.runtime]` + `gpu-addon=1` + 一个**只会放一个空文件**的 addon 打通，用 `[dagu]` 日志确认 `/private/var/ngpu/*` 落盘与挂载可见性，再谈插件。

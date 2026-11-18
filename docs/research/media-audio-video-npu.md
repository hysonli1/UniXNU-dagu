# dagu 媒体栈调研：音频 / 视频编解码 / NPU

> 范围：小米平板 5 Pro 12.4（dagu，SM8250-AC，Adreno 650）上跑 iPadOS 17.7.11 (21H461) + 自建 XNU（from-source，非 Apple kernelcache）。
> 本文件分批写入。当前已完成 **§2 音频**、**§3 视频编解码**、**§4 NPU**；§5 依赖、§6 验证/取数 为占位。
> 取证环境：本地工作区 `D:\...\uinxnu-dagu-3`（Windows，只读参考）+ Mac `ssh mymac@192.168.8.34:/Users/mymac/Desktop/work/unixnu-dagu-3`（只读）。
> 本轮未改 Mac 仓库任何文件；临时产物在 Mac `/tmp/dagures/`（kernelcache 解压件 + strings，约 60 MB，可随时删）。

---

## 0. 结论摘要（当前状态）

| 线 | 判定 | 一句话理由（详见对应节） |
| --- | --- | --- |
| 音频 | **可做，但必须自写内核侧服务**；短期"静音可用"待验证 | iOS 17 的音频 HAL 是用户态 `BuiltinAudioPlugin` 经 `IOAudio2DeviceUserClient` 访问内核；dagu 自建内核里**没有** `IOAudio2Family`/`AppleEmbeddedAudio`，且 CS35L41 无 Apple 驱动 personality；可复用 sheng 的 CS35L43/I2C/GENI/HAL 插件代码（§2） |
| 视频硬解 | 不可行（H9 硬件不存在） | 237 个 kext 里**唯一**视频 codec 驱动是 `AppleAVE2.kext`（personality `ave2` → `AppleARMIODevice`，固件 `AppleAVE2FW_H9.im4p`）；dagu 硬件是 Qualcomm **Venus**，寄存器/固件/私有 ABI 全不同（§3.2、§3.4） |
| 视频软解 | 有可行路线（CMClass 插件） | VT 是用户态 CMClass 注册表；本镜像 `/System/Library/VideoDecoders/` 只有 `AV1SW.metallib`，H.264/HEVC 软解插件**未见到**（§3.3、§3.6） |
| 视频呈现 | 依赖 GPU/显示线 | IOSurface 在 dagu 内核里已可用（日志 `IOSurfaceRoot::installMemoryRegions()`）；Apple 侧显示是 `AppleMobileDispH9G`/`IOMobileGraphicsFamily`/`AGXG9G`，均按 Apple 私有节点匹配（§3.2、§5） |
| NPU | 不做也不阻塞 | 237 个 kext 里**没有 ANE kext**（`ANE`/`NeuralEngine`/`H11`/`H13` grep 全为 0 或误命中）；设备是 iPad7=A10X，本身无 Neural Engine；CoreML 无 ANE 时回落 CPU/GPU（§4） |
| 当前 SIGTRAP | **未归因到音频/视频驱动** | SpringBoard/mediaserverd 的 `brk #0` pc 在 dyld shared cache；穷举 4 KB slide 后只剩 Network.framework / MediaToolbox.framework 两解，MediaToolbox 与媒体管线强相关（§3.1） |

---

## 1. 取证基线（本轮已确认的事实）

1. **IPSW kernelcache 已解开**：`inputs/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw` 内 `kernelcache.release.ipad7`（16,238,580 B，IM4P→`bvx2`/LZFSE）解压后 46,415,900 B；从 `__PRELINK_INFO` 提 237 个 kext bundle 路径（`/System/Library/Extensions/*.kext`）。方法：Python ctypes 调 `libcompression.dylib`（`COMPRESSION_LZFSE=0x801`）。
2. **root DMG + SystemCryptex 只读挂载**（`044-76040-038.dmg` 5.16 GB、`044-76034-038.dmg` 3.30 GB，挂载名 `DawnUpdate21H461...OS` / `...SystemCryptex`，已 detach）：可看 `/System/Library/Audio/Plug-Ins/HAL/`、`/System/Library/Video/Plug-Ins/`、`/System/Library/VideoDecoders/`、`/System/Library/Extensions/`、`/usr/sbin/mediaserverd`。
3. **dyld shared cache**（SystemCryptex 内 `dyld_shared_cache_arm64` + 50 余个子缓存）：3354 个 image，`sharedRegionStart=0x180000000`，`sharedRegionSize=0xcc5f0000`，`maxSlide=0x20000000`。
4. **dagu 自己的内核里没有任何 Apple kext**：`UniXNU-dagu/board.toml` 的 `[components].include` 只有 `ArmDTPlatform, ArmCpu, SoftwareAES, XnuPrelink, DarwinBoot, ShengUfs, RamBlock, VerifiedRoot`；`UniXNU/components.toml` 全表也没有 audio/media/NPU 组件（只有 `Adreno740`/`AdrenoMetal`/`GopFramebuffer`/`QcomGeniSpi`/`QcomBaseband` 等）。
5. **boot log 证据**：`bootlog/run-data9/untagged-29c3e567/msgbuf.txt:557/631` 等行 `trap=0x3c pc=0x1b642f2ec lr=0x1b642f2ec far=0x204a40cb0 esr=0xf2000000`（`0x3c`=ESR_EC_BRK_AARCH64，`ISS=0` ⇒ `brk #0`），SpringBoard 与 mediaserverd 同 pc/lr。
6. **设备树字符串**：`inputs/stock.fdt` 含 `cirrus,cs35l41`（4）、`cs35l41@41`（2）、`qcom,wsa881x`（4）、`wcd938x_reset_active/_sleep`、`bolero-cdc`、三个 `*_swr_master`、`qcom,glink/adsp`、`pil_adsp_region@8bb00000`、`vote_lpass_audio_hw`（详见 §2.2）。

---

## 2. 音频

### 2.1 iOS 17 的音频栈到底依赖什么（内核侧）

**结论：iOS 17 用 IOAudio2 家族，不用 AppleHDA，也不用 IOAudioFamily(v1)。**

- 本镜像 237 个 kext 中与音频相关的全集（`kernelcache` 抽取）：`IOAudio2Family.kext`、`IOAudioCodecs.kext`、`AppleEmbeddedAudio.kext`（含 PlugIns：`AppleCS42L83Audio`、`AppleCS46L10Audio`、`AppleHawkingAudio`、`AppleMAX98723Amp`）、`AppleCSEmbeddedAudio.kext`、`AppleEmbeddedAudioLibs.kext`、`AppleAudioClockLibs.kext`、`AppleARMIISAudio.kext`、`AppleIISController.kext`、`AppleAE2Audio.kext`、`AppleMikeyBusAudio.kext`、`AppleEmbeddedMikeyBus.kext`、`IOMikeyBusFamily.kext`、`ApplePDMAudioT8011.kext`、`AppleUSBAudio.kext`、`AppleUSBDeviceAudioController.kext`、`ExclavesAudioKext.kext`、`IISAudioIsolatedStreamECProxy.kext`、`IOAVFamily.kext`（`IOAVAudioDriver` 等，HDMI/外接屏方向）。
  - **`AppleHDA` 命中数 = 0**（iOS 无 AppleHDA）。
  - **没有 `IOAudioFamily.kext`（v1）**：只有 `IOAudio2Family`。开源仓库 [apple-oss-distributions/IOAudioFamily](https://github.com/apple-oss-distributions/IOAudioFamily) 里能查到 `IOAudioDevice.cpp/.h`，但 **`IOAudio2Device` 是否在该开源仓库内未知**（未在本机源码/SDK 中检索到 `IOAudio2*` 头文件：`iPhoneOS17.5.sdk` 内无 `Kernel.framework` 头）。⇒ 想 subclass 就必须先解决 `IOAudio2Device` 定义来源问题（见 §2.3）。
- 核心 IOClass（同一 kernelcache 的字符串）：`IOAudio2Device`、`IOAudio2DeviceUserClient`、`AppleEmbeddedAudioDevice`、`AppleEmbeddedAudioGroup`、`AppleEmbeddedAudioButtons`、`AppleEmbeddedAudioHeadsetSwitch`、`AppleAudioFirmwareDownloader`（**Apple 内嵌音频要下 DSP 固件**）、`AppleAudioDeviceTreeHelper`、`AppleAudioStreamFormatter`、`AppleAudioQueue`、`AppleAudioClock`。
- **匹配键（`IONameMatch`，即"设备树节点必须长成什么样"）**：`audio-control,cs42l83` / `audio-control,cs46l10` / `audio-control,hawking` / `audio-control,max98723`（codec/amp）；`audio-data,{external,hdmi,voice,baseband-voice,bluetooth-voice,hawking,haptics-external,audio-loopback,mck-only,actuator,reference,tap,dsp-debug1,dsp-debug2,maggie-debug,cs42l83-input,cs42l84-input,mikeybus-secondary,virtual-secondary}`（I2S/数据端点）；`i2s-switch,s5l8960x`、`i2s-switch,t8010`、`mca,s8000`、`aop-i2s-switch,t8010`、`pdm,t8011`（数字麦）、`hifidec,t8011`。
  - 关键点：**AppleEmbeddedAudio 只按 Apple 自己的节点名匹配**，`cs35l41`、`wsa881x`、`wcd938x` 都不在列表里 ⇒ 拿 Apple 现成驱动直接吃 dagu 的功放是**不可能的**（§2.3 判定依据之一）。
- 平台依赖（同 kext 表的 `OSBundleLibraries`）：`com.apple.driver.AppleARMPlatform`、`AppleIISController`、`AppleAudioClockLibs`、`IOMikeyBusFamily`、`IOAudio2Family`、`AppleCSEmbeddedAudio`、`AppleEmbeddedAudio`。⇒ 音频通路在 Apple 侧是 **platform(ARMPlatform/PMGR) → IIS/SoundWire 控制器 → codec/amp → AppleEmbeddedAudio 的 IOAudio2Device** 四段式。

出处：
- 本地：`/Users/mymac/Desktop/work/unixnu-dagu-3/inputs/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw` → `kernelcache.release.ipad7`（本轮解压件 `/tmp/dagures/kernelcache.bin`、`/tmp/dagures/kexts.txt`、`/tmp/dagures/kc.strings`）。
- 参考文档：`UniXNU/docs/porting/power.md` §2（DSP/GLINK/SMP2P 传输）、§3（audio 路由与 period buffer）、§3.1（麦克风：WCD938x + SoundWire + TX decimator）、§5（power/RPMH）；线上同文 `unixnu.com/porting/power`。

### 2.2 iOS 17 的音频栈依赖什么（用户态 / ABI）

**结论：iOS 17 的内建音频 = 用户态 AudioServerPlugIn（`BuiltinAudioPlugin`）+ 内核 `IOAudio2DeviceUserClient`；没有独立 coreaudiod。**

- `/System/Library/Audio/Plug-Ins/HAL/` 实测内容：`BuiltinAudioPlugin.driver`、`AppleUSBAudio.driver`、`BTAudioHALPlugin.driver`、`AirPlayHalogen.driver`、`CarPlayHalogen.driver`、`OctaviaHalogen.driver`、`BasebandVoice.driver`、`AppleTimeSyncAudioClock.driver`、`NetworkUplinkClock.driver`。
- `BuiltinAudioPlugin.driver/Info.plist` 原文关键项（本轮 `plutil -p` 实读）：
  - `CFPluginTypes = { 443ABAB8-E7B3-491A-B985-BEB9187030DB => [28658990-2D00-4162-B5D5-44046971C915] }`，工厂 `BuiltinAudioFactory` ⇒ `443ABAB8-…` 即 `kAudioServerPlugInTypeUUID`（[Apple 文档](https://developer.apple.com/documentation/coreaudio/kaudioserverplugintypeuuid)），**确认是 AudioServerPlugIn 形态**。
  - `AudioServerPlugIn_IOKitUserClients = [IOPAudioClientManagerDeviceUserClient, IOPAudioLPMicDeviceUserClient, IOPAudioIOBufferDeviceUserClient, IOPAudioIsolatedIOBufferDeviceUserClient, IOPAudioVoiceTriggerDeviceUserClient, **IOAudio2DeviceUserClient**]` ⇒ 内建音频后端就是 `IOAudio2Device`（新机型额外有 `IOPAudio*` 一族）。
  - 二进制字符串含 `ASDTIOA2Device`、`BuiltinAudioFactory factory for AudioServerPlugin`（ASDT = AudioServerDriverTransports，对应 `AudioServerDriver.framework` / `AudioServerDriverTransports_IOA2.framework`）。
- 用户态框架清单（root 卷实读）：`AudioToolbox.framework`、`CoreAudio.framework`、`AudioToolboxCore.framework`、`AudioSession.framework`、`AudioSessionServer.framework`、`AudioServerApplication.framework`、`AudioServerDriver.framework`、`AudioServerDriverTransports_IOA2.framework`、`AudioServerDriverTransports_IOP.framework`、`AudioDSPManager.framework`；进程 `audiomxd`、`audioaccessoryd`、`audioclocksyncd`、`mediaserverd`。
- **没有硬件音频时会不会崩**：Apple 侧有"无设备"路径（Simulator/无声设备机上 CoreAudio 报 0 设备、app 拿到错误而非进程死），但**本机是否如此未验证**：现有日志里 mediaserverd 的 `brk #0` 尚未归因到音频（见 §3.1 占位；本轮不结论）。⇒ 记为"很可能静音可用，待验证"。

出处：本轮只读挂载 `044-76040-038.dmg`（root）+ `044-76034-038.dmg`（SystemCryptex）实读；[kAudioServerPlugInTypeUUID](https://developer.apple.com/documentation/coreaudio/kaudioserverplugintypeuuid)。

### 2.3 dagu 硬件自查（CS35L41 / WSA881x / WCD938x / SoundWire / ADSP）

**结论：dagu 是完整 Qualcomm 音频子系统：WCD938x codec + 两条/三条 SoundWire master + WSA881x 功放 + CS35L41 智能功放 + ADSP(audioreach/APR)。不是"只有两个 I2S 功放"的简单板。**

`strings -a inputs/stock.fdt | grep -i …` 实得（节点路径/属性名）：

| 类别 | 证据（stock.fdt 字符串） |
| --- | --- |
| Codec (WCD938x/bolero) | `/soc/qcom,msm-audio-apr/qcom,q6core-audio/bolero-cdc`、`bolero-cdc/rx-macro@3200000`、`tx-macro@3220000`、`wsa-macro@3240000`；`wcd938x_reset_active` / `wcd938x_reset_sleep`（pinctrl） |
| SoundWire | 三个 master：`rx_swr_master`、`tx_swr_master`、`wsa_swr_master`；`qcom,swr-mstr`（3）；`wsa_swr_clk_pin/data_pin` 及 `*_active/_sleep` pinctrl；`VA_SWR_CLK`、`VA SWR_ADC0..3`（VA macro 侧 ADC） |
| WSA881x 功放 | `qcom,wsa881x`（4）；SoundWire 器件 ID：`wsa881x@20170211`、`@20170212`、`@21170213`、`@21170214` |
| CS35L41 功放 | `cirrus,cs35l41`（4）、`cs35l41@41`（2）；中断 pinctrl `cs35l41_int_speaker`、`cs35l41_int_speaker_rcv` |
| ADSP / audioreach | `qcom,msm-audio-apr/qcom,q6core-audio/sound`、`.../vote_lpass_audio_hw`（LPASS 供电投票节点）；`qcom,glink/adsp`、`qcom,smp2p-adsp`、`ipcc-self-ping-adsp`；`qcom,glink/cdsp`、`msm_cdsp_rm`、`msm_hvx_rm`；保留内存 `pil_adsp_region@8bb00000`、`adsp_region`、`pil_cdsp_region@87800000`、`cdsp_region` |
| DAI / 路由 | 大量 `qcom,msm-dai-q6*`（`be-afe-pcm-rx/tx`、`tdm-quin-tx-0`、`incall-music-rx`、`hdmi`、`dp`、`spdif-*`、`bt-sco-rx/tx`、`int-fm-tx`…） |
| fastrpc（NPU 相关，见 §4） | `qcom,msm-fastrpc-compute-cb`（15）、`qcom,msm_fastrpc_rpmsg`、`fastrpcglink-apps-dsp` |
| Venus（视频，见 §3） | `pil-venus` 保留内存、`venus_bus_ddr`、`venus_bus_llcc`、BUS `slv-qhs-venus-cfg` |

判读：
1. **有 WCD938x codec**（`wcd938x_reset_*` pinctrl + bolero-cdc 三个 macro），**有 SoundWire**（rx/tx/wsa 三个 master，`qcom,swr-mstr`），**有 ADSP/audioreach**（`qcom,q6core-audio`、APR `msm-audio-apr`、`glink/adsp`、`pil_adsp_region`）。
2. 播放链路大概率是 `WSA881x（SoundWire 直推扬声器）` + `CS35L41（I2S 或 SoundWire，做低音/智能功放）`；CS35L41 的 I2C 地址 0x41（节点名 `cs35l41@41`），中断线单独 pinctrl。
3. Apple 侧驱动 personality 只有 `cs42l83/cs46l10/hawking/max98723` ⇒ **没有任何一条现成 Apple 驱动能吃 dagu 的 codec/功放**。

### 2.4 可行性判定（音频）

| 路径 | 判定 | 理由 / 证据 |
| --- | --- | --- |
| 让 Apple 的 `AppleEmbeddedAudio` 直接驱动 dagu 硬件 | **不可行** | personality 只 match `audio-control,{cs42l83,cs46l10,hawking,max98723}` + `i2s-switch,s5l8960x` 等 Apple 节点；且我们的内核里根本没有 `AppleEmbeddedAudio.kext`/`IOAudio2Family.kext`（from-source 内核，不含 Apple prelinked kext） |
| 只"打桩"骗过检测、不出声 | **可行但收益低** | 发布一个名为 `IOAudio2Device` 的 nub + `IOAudio2DeviceUserClient` 用户客户端，让 HAL 认为有设备、方法返回 `kIOReturnUnsupported/NotReady`；可消除"没有音频设备导致上层断言"的风险（是否真需要，待 §3.1 归因后定） |
| 最小可用出声（不经过 DSP） | **可做，中等工作量（推荐先行）** | `LPASS I2S/TDM → CS35L41 直通模式`（不下 Cirrus DSP 固件，只做 I2C 寄存器初始化 + I2S 数据面）；I2C 走 GENI（dagu 已有 `QcomGeniSpi` 组件、无 GENI I2C，可移植 sheng `GeniI2c.h`）；FDT 已有 `msm-dai-q6/tdm-*` 与 `vote_lpass_audio_hw` |
| 完整音频（扬声器+麦克风+通话） | **可做，大工作量（1–3 月级）** | 需要 `ADSP + GPR/AudioReach`（参考 `UniXNU-sheng` 的 `ShengAdsp.h`/`ShengGpr.h`/`ShengAudioReach.h`/`AudioProbe.cpp`）+ WCD938x SoundWire 编解码 + WSA881x 枚举 + TX 麦克风路径（power.md §3.1 给了 SM8550 的完整 route 参考） |
| 走用户态 HAL 插件（自写 AudioServerPlugIn） | **可做，但安装位置待验证** | iOS 的 HAL 目录 `/System/Library/Audio/Plug-Ins/HAL/` 在 sealed root 卷上；能否加第三方 bundle（或改镜像）**未知/待验证**；代码可复用 sheng `hal/ShengAudioPlugIn.c` + `package/ShengAudioService.cpp` |
| CS35L41 的 DSP 固件要不要 | **最小路径不要；完整路径可选** | 直通 I2S 模式只需寄存器序列；要用 Cirrus 自带 DSP（保护/调音/回声消除）才需要 `/vendor/firmware/cs35l41*.bin` + 相应 host 侧下载流程（`AppleAudioFirmwareDownloader` 是 Apple 自家 DSP 的，不适用） |

补充事实（power.md 给的 sheng 参考值，可作 dagu 移植对照）：SM8550 上 codec=WCD938x、reset gpio108、供电 ldob15、SoundWire 器件 1 挂在 TX master `0x6d30000`；播放 buffer 以「32 位地址 + 流号在高 16 位」交给 DSP，必须低于 4 GiB；**CoreAudio 假定 24 MHz 基准时钟，19.2 MHz 时基要修正，否则音频服务器 IO 周期偏长 25% 导致卡顿**——dagu 的 LPASS 时基是多少**未知，待查**（`vote_lpass_audio_hw` + LPASS 时钟树）。

### 2.5 落地方案（文件级改动点）

阶段 A0（0.5 周，先决）：**确认"没有音频驱动时 iOS 不因音频崩"**。
- 只做观测：复用现成诊断补丁 `UniXNU-dagu/patches/xnu/dagu-trap-report.patch` / `dagu-trap-record.patch` / `dagu-trap-commit.patch`（当前在 `patches/xnu/series` 里被注释掉，见文件内注释），把 `brk #0` 的 pc 归因到具体 image（方法见 §3.1）。
- 不改任何源码；只改设备仓库 `patches/xnu/series`（取消注释）+ 重建 kernel。

阶段 A1（2–4 周，最小出声，扬声器单路）：
1. `UniXNU-dagu/drivers/DaguAudio/`（新目录，设备专属）：
   - `DaguAudioService.cpp`：IOKit 服务与用户客户端（A1 先走"自定义 user client + 自写 HAL 插件"，绕开 `IOAudio2` 私有 ABI）。
   - `DaguCs35l41.c`：CS35L41 I2C 初始化/上电/音量（对照 sheng `package/ShengCs35l43.c`，同一 Cirrus 家族）。
   - `GeniI2c.h/.c`：GENI I2C 传输（对照 sheng `package/GeniI2c.h`，`geni_i2c_prepare/start/event/timeout`）。
   - `LpassI2s.c`：LPASS I2S/TDM 控制器 + 时钟/power vote（对照 FDT `msm-dai-q6/tdm-*`、`vote_lpass_audio_hw`）。
   - `hal/DaguAudioPlugIn.c`：AudioServerPlugIn 工厂（对照 sheng `hal/ShengAudioPlugIn.c`，`kAudioServerPlugInTypeUUID=443ABAB8…`）。
2. `UniXNU-dagu/scripts/build-dagu-audio.py`（新脚本）：参照 `scripts/build-sheng-ufs-dagu.py` / `scripts/build-arm-driver.py` 的模式，产出 `build/dagu-audio/libDaguAudio.a` + late.o；A1 阶段不需要 ABI 绑定（自有类名 + 自有 user client）。
3. `UniXNU-dagu/board.toml`：
   - `[kernel] archives` 增加 `"build-dagu-audio.py"`（裸文件名 → `tree/scripts/`，见 AGENTS.md §2.1/§2.6）；
   - `kernel_args` 增加 `dagu-audio=1`（开关，默认关）；
   - 不要动 `[components].include`（组件登记在官方 `UniXNU/components.toml` 才算 component；设备侧先用 archives 路径）。
4. `UniXNU-dagu/configs/dagu_defconfig`：A1 只需要一个自有开关（例如 `CONFIG_XNU_DAGU_AUDIO=y`）。**注意**：新增 `CONFIG_*` 若要在 XNU 源码里被识别，通常需要 arch/configs 里的 Kconfig/配置项（属官方仓库）⇒ 先确认项目里已有的做法（`CONFIG_XNU_SHENG_PMGR` 是官方 arch 配置），**这项可能要走上游 PR，或退化为 boot-arg/编译期宏，标注待定**。
5. `UniXNU-dagu/dts/dagu.dts`：**默认不加节点**——AGENTS.md 明说该文件只放内存节点（UFS 节点一加就冻死）。A1 的寄存器基址/中断/GPIO 先按"驱动内常量 + board.toml/脚本生成"处理（与 `build-sheng-platform-power-dagu.py`、`build-sheng-ufs-dagu.py` 的既有做法一致）；真要加 DT 节点，先单独实验证明不影响启动。
6. `UniXNU-dagu/docs/`：记录 route（codec/amp 型号、I2C 地址、GPIO、时钟、采样率）与验证结果（AGENTS.md §3.4）。

阶段 A2（1–3 月）：ADSP + audioreach（GPR/APM）接 WCD938x + WSA881x + 麦克风。
- 参考 `UniXNU-sheng/package/{AdspProbe.cpp,ShengAdsp.h,ShengGpr.h,ShengAudioReach.h,AudioProbe.cpp,ShengAudioService.cpp}`（线上文档 `unixnu.com/porting/power` §2/§3 已按执行顺序列出）。
- 新增 `UniXNU-dagu/drivers/DaguAudio/{DaguGpr.c,DaguAudioreach.c,DaguWsa881x.c}`；`build-dagu-audio.py` 增加对应的 DSP 固件打包步骤（固件不入库，按 AGENTS.md §2.7 只进 `.cache/firmware` + `proprietary-files.txt`）。
- DSP 侧需要 `pil_adsp_region`/GLINK/SMP2P 传输（sheng `AdspProbe.cpp` 是现成模板）。

### 2.6 需要用户提供的信息（音频）

1. **Android 侧音频配置**（最关键，决定 route/时钟/端口号）：
   - `/vendor/etc/audio/`（`audio_policy_configuration.xml`、`audio_policy_configuration_a2dp_offload_disabled.xml` 等）、`/vendor/etc/mixer_paths*.xml`、`/vendor/etc/audio_effects.conf`、`/vendor/etc/acdbdata/`（q6 的 ACDB，audioreach 拓扑用）。
   - `/vendor/lib64/libcirrus*`/`libcs35l41*` 若存在，以及 `/vendor/firmware/cs35l41*.bin`、`/vendor/firmware/wsa881x*.bin`（WSA 也需要固件）、`/vendor/firmware/adsp*`（`adsp.mbn`/`adsp*` 分片）。
2. **Android `dmesg`**（冷启动一段即可）：CS35L41 的 I2C 总线号/地址/中断号/复位 GPIO、WSA881x SoundWire 枚举日志、LPASS 时钟频率与 power domain 名、`swr_master` 基址。
3. **Android `/proc/device-tree` 或反编译后的 DTB**（比 stock.fdt 字符串更完整：`reg`、`interrupts`、`clocks`、`power-domains`、`qcom,swr-mstr` 的 `reg` 基址）。
4. **实际硬件确认**：dagu 到底几路扬声器、CS35L41 是 I2S 还是 SoundWire 接法（看原理图或 vendor DTS 的 `sound` 节点 `audio-routing`）、是否有听筒/受话器（`cs35l41_int_speaker_rcv` 暗示有 receiver）。
5. **产品取舍**：先只做"扬声器播放"，还是必须"麦克风+通话"（决定是否一上来就做 ADSP/audioreach）。

### 2.7 风险（音频）

- `IOAudio2Device` 的类定义/ABI 来源不明（不开源、SDK 无头）⇒ A1 用自有 user client + 自写 HAL 插件规避；若最终要走 Apple `BuiltinAudioPlugin` 自动接管，需要逆向 `IOAudio2DeviceUserClient` 的 external method 表（风险高，参照 ShengUfs 194 槽 dispatch table 的教训）。
- sealed root 卷：自写 HAL 插件的安装路径未验证（iOS 是否只认 `/System/Library/Audio/Plug-Ins/HAL`）。
- LPASS 时钟/供电：没有 `vote_lpass_audio_hw` 级别的 power vote 会导致"寄存器写进去没声音"或总线挂死；dagu 现有 PMGR shim（`build-sheng-platform-power-dagu.py`）是否覆盖 LPASS 域**未知**。
- CS35L41 无 DSP 固件时的直通模式需要正确的 I2S 位宽/主从配置，配错表现为爆音/无声而非崩溃。
- 24 MHz vs 19.2 MHz 音频时基（power.md 明确警告）——dagu 未测。

---

## 3. 视频编解码

> 结论先行：**dagu 上"让 Apple 的 H9 codec 工作"不可行**（H9 ≠ Venus，且 Apple 驱动只绑 Apple 自己的 `ave2` 节点）；**打桩可做但只能防崩**，而且要先查清用户态到底按什么名字找服务（未知）；**纯软件解码有可行落点**（VideoToolbox 是 CMClass 插件注册表，本镜像已有 AV1 软解痕迹），但 H.264/HEVC 现成软解**是否存在未知**。

### 3.1 先说那个 `brk #0`：现在能说到哪一步

- 事实：`bootlog/run-data9/untagged-29c3e567/msgbuf.txt:557/631/676/718` 与 `:575/681`（mediaserverd）记录完全一致：`trap=0x3c pc=0x1b642f2ec lr=0x1b642f2ec far=0x204a40cb0 esr=0xf2000000`。`0x3c`=ESR_EC_BRK_AARCH64、`ISS=0` ⇒ 显式 `brk #0`；`pc==lr` 说明是 `bl helper; brk #0` 的固定断言/崩溃桩（helper 正常返回后落到 brk）。
- 该 pc 落在 dyld shared cache 区（`0x180000000` 起）。本轮解析 21H461 的 DSC（`SystemCryptex/.../dyld_shared_cache_arm64*`，3354 image，`maxSlide=0x20000000`）：
  - 假设 slide=0 时，`0x1b642f2ec` 恰好落在 `/System/Library/VideoEncoders/H9.videoencoder`（load `0x1b63f1000`，__TEXT `0x106ff8`）+`0x3e2ec`，但该地址**不是** `brk`（该 image 全文只有 1 条 `brk #1` @ +0x95e18）⇒ **运行时 cache 有 slide，不能按 slide=0 归因**。
  - 穷举"cache 内任一条 `brk #0` + 4 KB 对齐 slide"的自洽解，全 cache 只有 2 个：`Network.framework`（S=`0x17050000`）与 `MediaToolbox.framework`（S=`0xf348000`）。
- 旁证：`otool -L /usr/sbin/mediaserverd` 直接链 `AudioToolbox`、`CoreMedia`、`MediaToolbox`（**没有**直接链 `Network`/`VideoToolbox`）；`SpringBoard` 本体只有 120,864 B，是 stub，真码在 `SpringBoard.framework`（在 DSC 里）。
- 推论（**未证实**）：更可能是 **MediaToolbox** 里的断言（媒体管线初始化/拿不到 codec 或显示服务），而**不是音频**。要落定必须拿到 cache slide。
- 定 slide 的可行方法（下一轮可直接做）：XNU 里可读 `task->all_image_info_addr` 指向的 `dyld_all_image_infos`，其中 dyld4 带 `sharedCacheBaseAddress`（字段名/偏移**待验证**）；在 `UniXNU-dagu/patches/xnu/dagu-trap-*.patch` 里随 `pc` 一起打印即得 slide；比抓 `.ips` 靠谱（`.ips` 在首次解锁前是 data protected，见 `patches/xnu/series` 注释）。

### 3.2 iOS 17 视频栈的内核侧事实（kext / 匹配键 / 固件）

同一份 21H461 kernelcache 解压件里（`/tmp/dagures/kexts.txt`、`kc.strings`）：

| 角色 | kext / personality / 匹配键 | 备注 |
| --- | --- | --- |
| 硬件编解码（H9） | `AppleAVE2.kext` = `com.apple.driver.AppleAVE2`；personality `ave2` → `IOClass=AppleAVE2Driver`，`IOProviderClass=AppleARMIODevice`，`IONameMatch=[ave2]` | 依赖含 `com.apple.iokit.IOSurface`、`AppleARMPlatform`；类名还有 `AVDevice`、`AVDeviceUserClient`、`AVDeviceExecEnv`、`AppleAVE2UserClient`、`AVDisplayMemory`/`AVDisplayMemoryUserClient` |
| 固件 | IPSW `Firmware/ave/AppleAVE2FW_H9.im4p`（1,094,225 B） | 与 dagu 的 Venus 固件无关 |
| 显示控制器 | `AppleMobileDispH9G.kext`；personality `AppleADBE0-8970X` → `IOClass=AppleCLCD`，`IONameMatch=[disp0,t8010, disp0,t8011]`，`BacklightMatching.backlight-control` | 依赖 `IOAVFamily`、`IOMobileGraphicsFamily`、`AUC` |
| 帧缓冲家族 | `IOMobileGraphicsFamily.kext` → `IOMobileFramebuffer`、`IOMobileFramebufferUserClient`、`...Legacy`、`...Shim`、`...TilingMgr`、`...Service` | 闭源；[theapplewiki](https://theapplewiki.com/wiki/IOMobileFramebuffer)：A14/M1 起大部分功能移入 DCP |
| 缩放/色彩 | `AppleM2ScalerCSC.kext`；`IOClass=AppleM2ScalerCSCDriver`，`IONameMatch=[scaler,s5l8960x]` | 依赖 `IOSurface 52.7.0` |
| GPU | `AGXG9G.kext`；personality `AGXG9G_A0` → `IOClass=AGXAcceleratorG9G_A0`，`IONameMatch=[gpu,t8011]`，`MetalPluginName=AGXMetalA10`，`IOGLESBundleName=AppleMetalGLRenderer`，`IOMatchCategory=IOAcceleratorES` | `/System/Library/Extensions/AGXMetalA10.bundle` 是 A10 的 Metal 驱动 bundle |
| JPEG | `AppleJPEGDriver.kext`；`IONameMatch=[jpeg,s5l8920x]` | 也依赖 `IOSurface` |

关键判读：**Apple 的媒体驱动全部按设备树节点名匹配 Apple 私有节点**（`ave2`、`disp0,t8011`、`gpu,t8011`、`scaler,s5l8960x`），provider 都是 `AppleARMIODevice`。dagu 既没有这些节点，也没有这些 kext（自建内核），所以"硬件编解码能力"在当前系统里**根本不存在**。

#### 3.2.1 取证补强（本轮 `grep` 实测）

`grep -ic` 于 `/tmp/dagures/kexts.txt`（237 行，每行一个 bundle）：

| 关键词 | 命中数 | 命中内容与判读 |
| --- | --- | --- |
| `AVE` | 3 | 真命中仅 `AppleAVE2.kext`；另 2 条是**误命中**：`ExclavesAudioKext`（cl-**ave**-s）、`IOSlaveProcessor`（S-**lave**） |
| `Video` | **0** | 没有任何 kext 名含 `Video`（说明 VT 编解码器确实在**用户态**，不在内核） |
| `H9` | 2 | `AppleH9CameraInterface.kext`（相机 ISP，不是 codec）、`AppleMobileDispH9G.kext`（显示控制器） |
| `HEVC` | **0** | 内核侧无 HEVC 字样 |
| `AVC` | 1 | 误命中 `AppleBasebandPCIMAVControl.kext`（PCI M-**AVC**-ontrol）；真 AVC 只出现在 `AppleAVE2` 二进制里的 `AVE_AVC_*` 函数名 |

`AppleAVE2.kext` 的 `__PRELINK_INFO` 原文（`kc.strings` 内嵌 plist，本轮实读）：
- `CFBundleName = "H264 Video Encoder"`、`CFBundleVersion = 760.31.1`、`CFBundleIdentifier = com.apple.driver.AppleAVE2`、源码路径 `/Library/Caches/com.apple.xbs/Sources/AppleAVE2/Driver/AppleAVEDriver.cpp`；
- personality `ave2`：`IOClass = AppleAVE2Driver`、`IOProviderClass = AppleARMIODevice`、`IONameMatch = [ave2]`；
- `OSBundleLibraries`：`com.apple.kpi.{bsd,libkern,mach,iokit,unsupported}`、`com.apple.iokit.IOSurface`、`com.apple.driver.AppleARMPlatform`、`com.apple.iokit.CoreAnalyticsFamily`。
- 二进制符号可见编码器私有接口：`AVE_AVC_CheckInfo/GeneratePPS/GenerateSlice`、`AVE_AXI2AF`、`AVE_Analytics_*`、`AVE2` ⇒ 这是一套**Apple 自有的 codec 命令/分析接口**，无公开文档。

> 顺带修正一处易误读：`kc.strings` 里 `grep -i ane` 有数百命中（`plane`/`lane`/`vop_coded` 等），**不能**当 ANE 存在的证据；真正的 ANE 类名只有 `H11ANEIn*`/`NeuralEngineDevice*`，且无对应 kext（§4）。

**硬解不可行的一句话证据**：Apple 硬解 = `AppleAVE2Driver` 绑 `ave2` 节点 + 固件 `Firmware/ave/AppleAVE2FW_H9.im4p` + `AVE_*` 私有命令 ABI；dagu 的硬件是 Qualcomm **Venus**（`pil-venus` 保留内存、`venus_bus_ddr`/`venus_bus_llcc`、`slv-qhs-venus-cfg`、`venus.mbn` 固件、HFI 命令队列），**硬件、固件格式、命令 ABI 三者都不同，零可复用性**（Venus 侧出处：`inputs/stock.fdt` 字符串，见 §2.3 表；AVE2 侧出处：上文 plist）。

### 3.3 用户态：VideoToolbox 怎么选实现、有没有纯软件回退

- VT 的编解码器是**用户态 CMClass 插件**，按属性挑实现。本镜像 `/System/Library/Video/Plug-Ins/AppleVideoEncoder.bundle/Info.plist` 实读：
  - `CMClassID=com.apple.videotoolbox.videoencoder`、`CMClassImplementationID=com.apple.videotoolbox.videoencoder.ave.hevc`、`CMFactoryFunction=AVE_CreateInstance`、`CMManufacturer=Apple`；
  - `CMMatchingInfo={VTCodecType=hvc1, VTIsHardwareAccelerated=1, VTIsParavirtualizationAware=1, VTQualityRating=90}`。
- 同目录还有 `AppleMCTF.bundle`（时域滤波）；`/System/Library/VideoDecoders/` **只有** `AV1SW.metallib`（86,916 B）——说明"软件解码器"在这个系统里也是 CMClass 形态（AV1 软解用 Metal 做）。
- DSC image 表里有 `/System/Library/VideoEncoders/H9.videoencoder`（H9 系列的编解码用户态件）；`VideoToolbox.framework` 本体不留二进制（在 DSC 里），磁盘上只有 `default.metallib`（2,285,468 B）与 `XPCServices/videodecodeservice.xpc`。
- 选择/回退机制（公开文档）：
  - app 侧用 `VTIsHardwareDecodeSupported()` 探测（[Apple 文档](https://developer.apple.com/documentation/videotoolbox/2887343-vtishardwaredecodesupported)）；
  - 会话规格 `kVT...Specification_{Enable,Require}HardwareAccelerated*`：`Enable=false` 是"**强制 VT 内置软件编解码器**"，`Require=true` 才会因缺硬件而报错（[OxideAV 文档](https://github.com/OxideAV/oxideav-videotoolbox)）；
  - 社区结论：iOS 对 HEVC 有软件解码回退（[StackOverflow 修订页](https://stackoverflow.com/revisions/3bc560e0-529d-41cf-8d25-7ec04e487481/view-source)）。
- **没有 Apple 硬件时会不会 `brk`**：取决于具体调用路径。已知事实是"无 `ave2` ⇒ 没有硬件解码器 ⇒ VT 只能找软件实现"；若某组件（Mediaserverd/SpringBoard/MediaToolbox）硬性要求解码器或显示服务，就可能在错误分支上断言——本机现象（§3.1）与此一致，但**归因未定**。

### 3.4 可行性判定（视频）

| 目标 | 判定 | 理由 |
| --- | --- | --- |
| 让 Apple `AppleAVE2`/H9 硬解在 dagu 上工作 | **不可行** | H9 是 Apple 自研 codec IP：personality 只绑 `ave2`（`AppleARMIODevice` 子节点），配套 `AppleAVE2FW_H9.im4p`、SMMU/IOP 上下文与寄存器接口全是 Apple 私有；dagu 的硬件是 Qualcomm **Venus**，两者没有任何可复用性 |
| 接 Venus 硬解 | **短期不可行**（长期 XL） | 需要自写 Venus kext（固件 `pil-venus` 保留内存、`venus_bus_ddr/llcc` 投票、SMMU 上下文、`slv-qhs-venus-cfg`），还要让用户态 VT 认它——而 AVDevice 的 external method 表闭源，等于再造一套私有 ABI |
| 打桩（只防崩） | **可做，但前置未满足** | 要先知道用户态按什么类名/属性找服务（`AppleAVE2Driver`？`AVDevice`？`ave2` 节点属性？）——**未知**，需 DSC 字符串/RE 或运行期观测；打桩只把"崩"换成"明确错误" |
| 纯软件解码（系统内） | **有落点，条件未确认** | VT/CMClass 机制支持软件实现（AV1SW 为证）；但 H.264/HEVC 的软件解码器是否已存在于本镜像（DSC 内/MediaToolbox 内）**未知** |
| 纯软件解码（自写插件） | **可做（中等工作量）** | 写 `*.videodecoder` CMClass bundle（`VTIsHardwareAccelerated=0`），内部用 libavcodec/openh264，输出 `CVPixelBuffer`（IOSurface 由内核提供，dagu 已有）；难点是 bundle 安装位置在 sealed root 卷 |
| 绕开 VT（自研播放器） | **可做，工作量中** | 应用层自己解（libavcodec）+ 呈现（Metal 或 CPU 写 framebuffer）；不受系统媒体栈断言影响，但只有自家 app 受益 |

### 3.5 最小打桩方案（分阶段，先验证再写代码）

**S0（不改内核，先定因）**：重新启用现有诊断补丁拿 pc → 定 slide → 定 image（§3.1 方法）。若最终确认崩在 MediaToolbox 且与"没有解码器/没有显示"相关，再往下走；若崩点与媒体无关（例如 Network/其它框架），视频线不动。

**S1（最小 nub，不做真功能）**：在自建内核里注册一个 IOClass（类名可任取，参照项目已有做法 `NativeUfsBlock`/`ShengPlatformPower`），挂在 `AppleARMIODevice` 之下、节点名 `ave2`，并**只发布属性、不开硬件**。目的：把"没有这个服务"变成"有这个服务但不可用"。

**S2（user client 返回明确错误）**：再注册一个名为 `AVDeviceUserClient` 的 user client（名字**待验证**：可能与 `AppleAVE2UserClient`/`AVDevice` 之一对应），`externalMethod` 全部返回：
- `kIOReturnUnsupported` = `0xE00002C7`（"这个操作不支持"），或
- `kIOReturnNotReady` = `0xE00002D8`（"设备存在但没准备好"，更贴近"硬件不在"）。
让上层走 error 分支而不是断言；**必须快速返回，不能阻塞**（否则把 `brk` 换成 hang）。

**S3（能力声明）**：不要伪造 `IOSurface`/Metal 能力；`VTIsHardwareDecodeSupported()` 是用户态函数，无硬件解码器时自然返回 false，不需要内核配合。

**边界**：打桩**不会**带来解码能力，只是让系统在"无 codec"下继续跑；真正的播放要靠 §3.6 的软解或 Venus。

**打桩成功的判据（唯一硬指标）**：`mediaserverd` 与 `SpringBoard` **不再出现 `brk #0`** —— 即 `bootlog/*/msgbuf.txt` 里 `comm=mediaserverd ... sig=5`、`comm=SpringBoard ... sig=5` 计数归零（对照 `run-data9`：SpringBoard 6 次、mediaserverd 3 次），且 `ps` 能看到 `mediaserverd` 存活 60 s 以上。若打桩后变成 hang 或无响应，视为失败（回到 S0 重新定因）。

### 3.6 纯软件解码的可行落点（细化）

1. **系统内 CMClass 插件**（推荐长期）：
   - bundle 形态照抄 `AppleVideoEncoder.bundle`（`Info.plist` 的 `CMClassImplementations` 数组 + `CMFactoryFunction`），把 `CMClassID` 改为解码器类、`VTIsHardwareAccelerated=0`、`VTCodecType=avc1/hvc1`；
   - 安装点：`/System/Library/Video/Plug-Ins/` 或 `/System/Library/VideoDecoders/`——两者都在 **sealed root 卷**上，能否追加**未知/待验证**（可选做法：改 root 镜像重刷，或让 HAL/加载器从 Data 卷读，需实测）；
   - 实现：libavcodec/openh264 解出 NV12/BGRA → 建 `IOSurface` 背衬的 `CVPixelBuffer`（dagu 内核的 `IOSurfaceRoot` 已工作，日志 `IOSurfaceRoot::installMemoryRegions()` 为证）。
2. **应用侧软解**（保底）：自研播放器直接用 libavcodec，呈现走 Metal（`NativeAdrenoMetal` 有 iOS target 构建：`build-turnip-darwin.py --target ios`、`build-adreno-metal-plugin.py --target ios`、`make-gpu-addon.py`，见 `UniXNU/docs/porting/gpu.md` §4）或 CPU 拷贝到 GOP framebuffer（dagu 现有 `dagu-video-physical.patch` 的 console 通道）。
3. **H.264/HEVC 现成软解**：本镜像磁盘上只有 `AV1SW.metallib`，没有 H.264/HEVC 软解 bundle ⇒ **很可能没有**，但 DSC 内是否藏有实现**未知**（可用 `strings` 扫 DSC 的 `VideoToolbox`/`MediaToolbox` 段落验证）。

### 3.7 文件级改动点（视频）

| 目的 | 文件 / 改动 |
| --- | --- |
| 取证（本轮即可做，不改功能） | `UniXNU-dagu/patches/xnu/series`：取消注释 `dagu-trap-report.patch` / `dagu-trap-record.patch` / `dagu-trap-commit.patch`（三个文件已存在，`series` 里被注释，见其说明）；可选在 `dagu-death-report.patch` 里追加打印 `dyld_all_image_infos.sharedCacheBaseAddress` 以定 slide |
| 打桩 nub | 新增 `UniXNU-dagu/drivers/DaguAvStub/`（`DaguAvStub.cpp`：注册 nub + `AVDeviceUserClient`）；新增 `UniXNU-dagu/scripts/build-dagu-avstub.py`（仿 `build-arm-driver.py` 的产物形态） |
| 挂到构建 | `UniXNU-dagu/board.toml`：`[kernel] archives += "build-dagu-avstub.py"`；`kernel_args += "dagu-avstub=1"`（默认关） |
| 软解插件打包（后期） | 新增 `UniXNU-dagu/scripts/make-media-addon.py`（仿 `make-gpu-addon.py` 的 addon 形态），payload 增 `--media-addon`；插件二进制不入库（AGENTS.md §2.7） |
| 文档 | `UniXNU-dagu/docs/` 记录实测到的服务名/类名/错误码；`porting.toml` 记 findings/evidence |
| 禁区 | 不动 `UniXNU/`（零修改原则）；不改 `dts/dagu.dts` 加显示/GPU 节点（AGENTS.md：该文件只放内存节点） |

### 3.8 三条验证判据（视频）

1. **不崩**：连续 3 次启动，`bootlog/*/msgbuf.txt` 中 `comm=SpringBoard ... sig=5` 与 `comm=mediaserverd ... sig=5` 均为 0 次（对照 `run-data9` 里 SpringBoard 6 次、mediaserverd 3 次）。
2. **明确错误而非崩溃**：无硬件解码器时 `VTDecompressionSessionCreate()` 返回确定错误码（如 `kVTCouldNotFindVideoDecoderErr=-12906`，**实际值待实测**），`VTIsHardwareDecodeSupported(kCMVideoCodecType_H264/HEVC)` 返回 false，且进程存活。
3. **真出帧**（软解落点验证）：用已知 H.264/HEVC 单帧，解出的 `CVPixelBuffer`/IOSurface 像素非全零（校验首行 CRC），并在屏幕（或 CPU 转存到 framebuffer）上可见。

### 3.9 未知 / 待验证（视频）

- 用户态到底用什么类名/属性查找硬件 codec 服务（决定打桩的"名字"）：**未知**。
- 运行时 cache slide（决定 §3.1 崩点归属）：**未知**，有可行取法但未做。
- 本镜像是否已带 H.264/HEVC 软件解码器：**未知**。
- sealed root 上能否追加 CMClass 插件：**未知**。
- Venus 固件/IOMMU 细节与工作量：**未知**（需 Android 侧 `venus` 固件 + dmesg）。

## 4. NPU（Neural Engine）

> 结论先行：**本 OS 镜像里没有任何 ANE kext，且这台设备（iPad7 = A10X）本身就没有 Neural Engine 硬件**；CoreML 在无 ANE 时官方回落 CPU/GPU。⇒ **NPU 线不阻塞、暂不做**；将来若要做 Qualcomm Hexagon（CDSP/fastrpc）推理，那是"另起一套用户态 runtime"的量级，与 CoreML 生态不互通。

### 4.1 镜像里有没有 ANE kext（本轮 `grep` 实测）

对 `/tmp/dagures/kexts.txt`（237 个 bundle，每行一条）：

| 关键词 | 命中数 | 命中内容与判读 |
| --- | --- | --- |
| `ANE` | 1 | **误命中** `AppleHurricaneErrorHandler.kext`（Hurric-**ane**）；`^AppleANE`、`ANE[0-9]`、`ANEIn` 等真模式：**0** |
| `Neural` | **0** | 无 `NeuralEngine*` kext |
| `H11` | **0** | 无 `AppleH11ANEInterface.kext`（A11 那一代的 ANE 驱动） |
| `H13` | **0** | 无 `AppleH13ANEInterface.kext` |
| `fastrpc` / `hexagon` / `hvx` | **0** | 内核侧无任何 Qualcomm NPU 相关驱动 |

⇒ **结论：237 个 kext 中 ANE 相关 = 0 个。**

### 4.2 内核里那些 ANE 字符串是什么（避免误读）

`kc.strings` 里确实能 grep 到 `H11ANEIn`、`H11ANEInDirectPathClient`、`H11ANEInUserClient`、`NeuralEngineDevice`、`NeuralEngineDeviceUserClient`、`NeuralEngineDeviceIndirectUserClient`、`AppleVirtIONeuralEngineDevice{,UserClient}`、`aned`（16 / 5 处）。但结合上下文看**不是驱动**：

- `H11ANEInDirectPathClient` 出现在一张**类名白名单表**里，邻居是 `com.apple.webkit.mach-bootstrap`、`com.apple.webkit.extension.iokit`、`IOSurfaceRootUserClient`、`AGXDeviceUserClient`、`HMToolbox` 等——这是 AMFI/entitlement 的 `iokit-user-client-class` 允许列表**跨机型共用**的字符串表，不表示本内核带了该驱动；
- `AppleVirtIONeuralEngineDevice*` 是**虚拟机半虚拟化**设备类（VM 里才有），与物理 ANE 无关；
- `aned` 是用户态 ANE 守护进程名（A11+ 机型才有），本镜像里没有对应硬件/kext。

⇒ 这些字符串只能证明"Apple 的代码里引用了这些类名"，**不能**证明本镜像具备 ANE 能力。判定仍按 4.1：无 ANE kext。

### 4.3 为什么本镜像本来就不该有 ANE（机型事实）

- 本 IPSW 的 kernelcache 是 `kernelcache.release.ipad7`，iPad7 = **iPad Pro 10.5"（A10X Fusion）**。
- Apple 的 Neural Engine 从 **A11 Bionic** 才开始有（[Apple Newsroom 2017-09 A11](https://www.apple.com/newsroom/2017/09/the-future-is-here-iphone-x/)，"A11 Bionic … a neural engine"）；A10X **没有** ANE。
- 所以"本镜像无 ANE kext"是**符合 Apple 设计**的正常结果，不是被裁掉了；也意味着**即便把 ANE kext 塞进自建内核也没有硬件可绑**（我们要面对的硬件是 Hexagon，不是 ANE）。

### 4.4 CoreML 在无 ANE 时怎么办（官方回落行为）

- CoreML 的执行后端由 `MLModelConfiguration.computeUnits` 决定：`.all`（默认，按可用性挑）、`.cpuOnly`、`.cpuAndGPU`、`.cpuAndNeuralEngine`（[Apple 文档 MLModelConfiguration.ComputeUnits](https://developer.apple.com/documentation/coreml/mlmodelconfiguration/computeunits)）。
- 在无 ANE 的机型上，`.all` 会**自动**用 CPU + GPU（GPU 侧走 Metal/MPSCNN），请求 `.cpuAndNeuralEngine` 时若不支持则回落而非报错（Apple 文档对 computeUnits 的说明即"系统在不可用时选择最接近的可用组合"）。
- 现实佐证：A10X 及更早机型长期跑 CoreML（`Vision`/`NaturalLanguage` 等系统框架都在用），Apple 从未要求 ANE —— **CoreML 不是 ANE-only**。
- 对我们更关键的一点：CoreML 的**模型编译器/运行时在用户态**（`CoreML.framework` + `Espresso`/`MIL` 后端），**不依赖内核侧 ANE kext**；只要 CPU/Metal 可用就能跑。dagu 已有 `IOSurfaceRoot`，Metal 侧有 `NativeAdrenoMetal`（`build-turnip-darwin.py --target ios`，见 `UniXNU/docs/porting/gpu.md` §4）——即 **CoreML 的"能跑"取决于 GPU 线，不取决于 NPU 线**。

⇒ **判定：NPU 线不阻塞任何目标，暂不做。** 若要"能跑模型"，把资源投到 GPU/Metal 线（§5）收益更高。

### 4.5 将来真要做：Hexagon（CDSP/fastrpc）vs ANE

一句话差异：**ANE 是 Apple 自研的固定功能矩阵引擎，由内核 `AppleH1xANEInterface` 半虚拟化暴露给用户态 `aned`/Espresso；Hexagon 是 Qualcomm 的 DSP，靠 `fastrpc`（`qcom,msm-fastrpc-compute-cb` + `msm_cdsp_rm`/`msm_hvx_rm` + `pil_cdsp_region@87800000`）把用户态 .so 远程调用到 CDSP 上跑**——两者从驱动模型到编程模型完全不同，**没有任何可复用的 Apple 侧代码**。

- 量级：接通 fastrpc 传输（GLINK/SMP2P + `qcom,msm_fastrpc_rpmsg`，FDT 里 15 个 `qcom,msm-fastrpc-compute-cb` 节点）≈ 数周；在上面跑 SNPE/QNN 或自写 HVX kernel ≈ 数月；且**CoreML 无法把计算下发到 Hexagon**（模型后端不认），只能自研 app 直接调。
- 因此：**只有出现"必须在设备上跑大模型推理"的明确产品需求时**才值得启动，否则维持 §4.4 的"不做"。

### 4.6 未知 / 待验证（NPU）

- 本镜像 DSC/用户态是否带 `aned`、`AppleNeuralEngine.framework`（用户态私有框架）未查（要挂 SystemCryptex，本轮不做）。
- iOS 17 CoreML 在"无 ANE + 有自研 GPU 驱动"下的实际可用性未实测（依赖 §5 GPU 线进度）。

## 5. 依赖关系（占位，下一轮）

## 6. 验证判据 / 风险 / 待验证（占位，下一轮）

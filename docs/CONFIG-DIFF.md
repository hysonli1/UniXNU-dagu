# dagu × sheng 配置差异对比（只读调查）

目标：找出"参考板 sheng 能出桌面、dagu 不能"的**配置层**原因。不改任何代码。

- 参考板：`refs/UniXNU-sheng/`（Windows `mirror/refs/UniXNU-sheng/`，快照 2026-11-16）
- 我们：`/Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU-dagu/`（Mac，权威）
- 官方文档与共享代码：`/Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU/`
- 两边同 OS profile：`ipados-17.7.11-21H461`（sheng 的 17.7 条目 = `os_overrides."ipados-17.7.11-21H461"`）

**已确认前提（不重复验证）**：驱动路径逐项一致；dagu 能出 logo、`transfer` 在跑（整屏 16384000 字节 status=0x0）、`accepted=4`；桌面不出。已有先例：`/chosen/display-scale` 缺失导致 SpringBoard 崩溃（属配置层）。

**本文所有"消费者"结论的判定方法**：在 `UniXNU`（官方共享代码/补丁/驱动/kits）+ `UniXNU-dagu`（我们的板级代码/补丁）里 grep 该键的**代码引用**（`PE_parse_boot_argn("X")`、DT 属性读取、plist 键读取、`build-*.py` 的构建期校验），**排除 `**/docs/**`、`*.md`、`board.toml` 注释本身**——只被文档/注释提到的算**无消费者**。

---

## 块 1：sheng `board.toml` 全键清单 + dagu 对应值

sheng 文件共 299 行（`mirror/refs/UniXNU-sheng/board.toml`），dagu 共 285 行（Mac `UniXNU-dagu/board.toml`）。

### 1.1 顶层键逐项

| 键 | sheng 值 | dagu 值/有没有 | 备注 |
|---|---|---|---|
| `board.name` | `sheng` (:4) | `dagu` (:5) | — |
| `board.soc` | `SM8550` (:5) | `SM8250-AC` (:6) | — |
| `board.soc_source` | `sm8550` (:8) | `sm8250` (:7) | — |
| `board.kit` | `sheng` (:7) | `dagu` (:10) | 决定 `{tree}/kits/<x>` 映射，板级 package 目录来源 |
| `board.os_profile` | `ipados-27.0.1-24A446` (:9) | `ipados-17.7.11-21H461` (:8) | **sheng 默认是 27**；与本板可比的 17.7 配置在 `os_overrides` 里 |
| `[userdata]` | first 3094592 / last 64007162 / 4096 (:12-15) | 0x113AF00..0x1D3AEFF / 4096 (:250-256) | 与桌面无关 |

### 1.2 `[components]`（决定哪些板级 archive 进内核）

| sheng (`:113`) | dagu (`:13`) |
|---|---|
| `ArmDTPlatform, ArmCpu, XnuPrelink, DarwinBoot, ShengPreflight, ShengUfs, RamBlock, GopFramebuffer, AppleKeyStoreState, Adreno740, AdrenoMetal` | `ArmDTPlatform, ArmCpu, SoftwareAES, XnuPrelink, DarwinBoot, ShengUfs, RamBlock, VerifiedRoot, GopFramebuffer` |

差异（sheng 有 / dagu 无）：
- `Adreno740`, `AdrenoMetal` — **GPU 驱动组件**。dagu 的 `dagu_defconfig:13` 明确 `# CONFIG_XNU_NATIVE_ADRENO is not set`。
- `AppleKeyStoreState` — keystore。dagu 无（dagu 用 `SoftwareAES`+`VerifiedRoot` 替代信任链，见 `dagu_defconfig:21-24`）。
- `ShengPreflight` — sheng 板级预检组件。dagu 无对应组件（dagu 用 `scripts/prepare-dagu-firmware.py`）。

dagu 有 / sheng 17.7 无：`SoftwareAES`, `VerifiedRoot`（信任/加密路径替代，与桌面无关）。

**sheng 的 17.7 override 组件表**（`board.toml:171`）也带 `Adreno740, AdrenoMetal, GopFramebuffer`，即**sheng 在 17.7 上出桌面时 GPU 组件是在的**。

### 1.3 `[kernel]`

| 键 | sheng (17.7 override, `:173-177`) | dagu (`:15-87`) | 消费者 |
|---|---|---|---|
| `defconfig` | `sheng_defconfig` | `dagu_defconfig` | — |
| `archives` | 20 项，含 `component:Adreno740`、`build-adreno740-kits.py`、`build-adreno740-accelerator.py`、`component:ShengHidInput`、`build-gop-legacy-display.py`、`build-boot-progress.py`、`build-sheng-platform-power.py` | 17 项，含 GPU **探针**（`build-dagu-gpu-probe.py` 等，非驱动）与 `build-gop-display-dagu.py --with-presenter` | 见 §1.7 |
| `config_fragments` | `arch:common.config, soc:sm8550.config, os:ipados.config` | `arch:common.config, soc:sm8250.config, os:ipados.config` | 同结构 |
| `patch_series` | `arch, soc, os, device` 四层 (`:177`) | `arch, soc, os, device` (`:82`)，但 **17.7 override 删掉 `os:` 层** (`:220-224`) | 见 §1.5 |
| `[kernel.embedded_components]` | 无 | `GopFramebuffer = "build-gop-display-dagu.py --with-presenter"` (`:86-87`) | dagu 独有（GopFramebuffer 是 `build=[]`，需嵌入） |

### 1.4 `[payload]` 与 `[payload.runtime]`

| 键 | sheng 17.7 (`:179-184`) | dagu (`:139-206`) | 桌面相关性 |
|---|---|---|---|
| `volume` | `SHENGESP` | `DAGU` | 无关 |
| `size_mib` | 208 | 160 | 无关（只影响容量） |
| `loader`/`title` | firmware / Boot | firmware / UniXNU - iPadOS 17.7.11 | 无关 |
| `skip_setup_tool` | **未设**（17.7 override 里无此键，且 `remove` 不掉） | `scripts/seed-data-skip-setup.py` + `skip_setup_args=["--no-auto-dim"]` (`:151-152`) | dagu 更完整（explicit） |
| `panic_screen` | 27 profile 有 `true` (`:59`)，17.7 未见 | **无**（`:195-199` 注释：padding cave 被占） | 无关桌面 |
| `dram_size` | `0x80000000` (2 GiB 声明) | `0x1c0000000` | 内存声明 |
| `[payload.adt].owned_memory_size` | `0x130000000` (4864 MiB) (`:95`) | `0x100000000` (4 GiB) (`:239`) | dagu 注释说明 4 GiB 是单段连续、6 GiB 上限 |
| `[payload.adt].packed_data_ramdisk` | `true` (`:96`) | `true` (:234) | — |
| `[payload.adt].persistent_data` | `true` (`:97`) | **无** | **待验证**：dagu 未设该键 |
| `[payload.adt].unique_chip_id` | `required` (`:98`) | `required` (:231) | — |
| `[payload.adt].chip_id` | `8142` | `0x164` (:230) | — |
| `root_match_volume_uuid` | `04769D26-…00F2` (`:184`) | 同 (`:246`) | — |
| `[payload.runtime]` | 17.7 override **整表 remove** (`:188` `remove=["payload.runtime", …]`) | **无该表** | 两边都没有 runtime 表 → 都不装用户态 payload |
| `[payload.runtime].appsync` | 27 profile `true` (`:81`) | 无 | 仅 27 |
| `[payload.runtime].wallpapers` | 27 profile `["ipados27","ipados27-floating"]` (`:69`) | 无 | 仅 27 |
| `launchd_job_environment."com.apple.iconservices.iconservicesagent"` | `FORCE_SOFTWARE_RENDERER="0"`、`CI_ENABLE_METAL_GPU="0"` (`:83-85`) | 无 | **死字符串**（见 §5）——且此表在 17.7 override 被 `remove` 掉 (`:188`) |

### 1.5 `[payload].kernel_args`（核心对比）

**sheng 17.7 全量（`board.toml:180`，共 45 项）**，按类分组，并标注**在我们树里有无代码消费者**（grep 证据见 §5）：

| 类别 | 参数 | 我方消费者 |
|---|---|---|
| 日志 | `-v`, `serial=3`, `debug=0x14e`, `kt_fixed_zones=120` | 有（XNU 原生/官方 kernel_args 惯例） |
| 显示（我已有） | `offline-legacy-register=1`, `offline-legacy-gop=1`, `offline-legacy-unit-scale=2`, `offline-legacy-pm=1`, `offline-legacy-validate=1`, `offline-legacy-transfer=1`, `offline-legacy-cpu-present=1`, `offline-legacy-phase=4`, `offline-mobile-graphics-client=1`, `offline-mobile-graphics-load=1`, `vsync=120` | 有：`UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp`（多处）+ `UniXNU/patches/xnu-12377/offline-component-load-probes.patch` |
| 显示（sheng 有/我无） | `boot-progress=2`, `banner=0`, `fb-gpu=1`, `gpu-metal=1`, `gpu-power=9`, `gpu-dcvs=1`, `gpu-addon=1`, `dpu-scanout=2`(仅27/26里有，17.7 无), `pmgr=2` | 见 §5 逐项 |
| 进程/守护 | `disable-watchdogd=1`, `lite=1`, `no-lc=1`, `staged-apps=1`, `boot-ui-focus4=SpringBoard`, `appsync=1`(仅27) | 见 §5 |
| 存储 | `native-ufs-root=1`, `data-persist=2`, `offline-apfs-load=1`, `-apfs_shared_datavolume` | 有（`offline-apfs-load` 有代码消费者；`-apfs_shared_datavolume` 是 XNU 原生） |
| 输入 | `touch=4`, `touch-hid=1`, `buttons=1`, `backlight=1`, `offline-hid-input=1`, `offline-hid-home=1`, `offline-key-events=1` | 见 §5 |
| CPU | `smp=1`, `cpufreq=4`, `armcpu-spi-ipi=1` | 见 §5 |
| 其他 | `pmgr=2`, `aks=1`, `wifi=5`, `-no_slto_panic`, `ml-timeout-lock-panic-scale=40` | 见 §5 |

**dagu 全量（Mac `board.toml:178-193`，共 21 项）**：
`-v`, `serial=3`, `native-ufs-root=1`, `native-ufs-diagnostics=1`, `log=1`, `msgbuf=1048576`, `data-persist=2`,
`offline-mobile-graphics-load=1`, `vsync=60`, `vsync-fixed=1`,
`offline-legacy-pm=1`, `offline-legacy-phase=4`, `offline-legacy-register=1`, `offline-legacy-gop=1`,
`offline-legacy-transfer=1`, `offline-legacy-cpu-present=1`, `offline-legacy-retire=1`, `offline-legacy-validate=1`,
`-apfs_shared_datavolume`

**dagu 有 / sheng 无**：`native-ufs-diagnostics=1`, `msgbuf=1048576`, `vsync-fixed=1`(17.7 无，27 有), `offline-legacy-retire=1`(17.7 无)。

> dagu `board.toml:189-192` 的注释声称「sheng 的 `disable-watchdogd`/`lite`/`appsync`/`staged-apps`/`no-lc`/`boot-ui-focus4`/`offline-apfs-load` 由我们**没有的** sheng 侧探针代码消费」。**这条注释至少对 `staged-apps`、`no-lc`、`offline-apfs-load` 三项是错的**——它们在官方 `UniXNU/patches/xnu-12377/` 里有 `PE_parse_boot_argn` 消费者，且这些补丁**已经在我们 arm64e arch series 里**。详见 §5。

### 1.6 `[adt]`（配置层最高优先怀疑对象）

| 表 | sheng | dagu | 说明 |
|---|---|---|---|
| `[adt.product.string]` | `model = "J120AP"`, `artwork-display-gamut = "sRGB"` (`:120-122`) | **完全没有 `[adt.product]`** | dagu 继承 OS profile 的 product 表（待核 §3） |
| `[adt.product.u32]` | `thin-bezel = 1` (`:125-126`) | **无** | — |
| `[adt.defaults.u32]` | `sleep-disabled=1`, `vmm-present=1`, `kern.maxvnodes=78848` (`:132-138`) | `vmm-present=1`, `sleep-disabled=1` (`:283-285`) | `kern.maxvnodes`：**OS profile 自带 66560**（`UniXNU/profiles/os/ipados-17.7.11-21H461/profile.toml:104`），sheng 只是按自己内存调大；dagu 未覆盖 → 用 66560 |
| `[adt.chosen.u32]` | `kernel-ctrr-to-be-enabled = 0` (`:142-144`) | `certificate-production-status=0`, `effective-production-status-ap=0`, `certificate-security-mode=1`, `effective-security-mode-sep=1`, `debug-enabled=1`, `display-scale=2` (`:268-281`) | dagu **多于** sheng；sheng 的 ctrr 项 dagu 无 |
| `[adt.buttons]` | `compatible="buttons"`, `device_type="buttons"`, `button-names=["hold","voldown","volup"]`, `home-button-type=2` (`:146-158`) | **完全没有 `[adt.buttons]`** | **重点候选**（§4） |
| `[adt.chosen].display-scale` | **无**（17.7 override 也没设） | **有 = 2** | 这是 dagu 已知的 SpringBoard 崩溃修复 |

### 1.7 `[bootimg]` / `[device_tree]` / `[firmware]` / `[package]`（与桌面无关，仅登记）

| 键 | sheng | dagu |
|---|---|---|
| `[bootimg].dtb` | `build/sheng/sheng.dtb` (`:103`) | 未设（注释掉 `:132`） |
| `[bootimg].dtb_node` | `splash_region` 重写为 `cont_splash_region` + reg (`:104`) | 未设 |
| `[device_tree]` | `device:dts/sheng.dts` + `soc:dts` (`:107-109`) | `device:dts/dagu.dts` + `soc:dts` (`:89-91`) |
| `[firmware]` | `sheng` / `sheng.dsc` / 5 个 preflight / `MuPatches/Gic-Spurious.patch` | `dagu` / `dagu.dsc` / 1 个 preflight (`prepare-dagu-firmware.py`) |
| `[firmware.defines]` | `ENABLE_SECUREBOOT=1`, `MEMORY_PROTECTION=TRUE`, `SHIP_MODE=FALSE`, `BUILDID_STRING` | `ENABLE_SECUREBOOT=0`, `DEVICE_MODEL=dagu` |
| `[package.defconfig]` | 4 个 profile 各一个 defconfig | 只有 `ipados-17.7.11-21H461 → dagu_defconfig` |

> `[bootimg].dtb_node` + `splash_region`：sheng 把 DT 里的 splash 区改成 `cont_splash_region`（连续 splash 内存）。dagu 未做。**参考未说明该节点与桌面出现的关系，标「待验证」**。

---

## 块 2：defconfig 对比

sheng 的 17.7 用 `configs/sheng_defconfig`（`mirror/refs/UniXNU-sheng/configs/sheng_defconfig`，23 行）；
dagu 用 `UniXNU-dagu/configs/dagu_defconfig`（64 行）。
**有效值以构建出来的 `.config` 为准**：`UniXNU-dagu/out/dagu/ipados-17.7.11-21H461/dagu/.config`（已核）。

| CONFIG | sheng_defconfig | dagu_defconfig | dagu 有效 .config | 消费者 / 影响 |
|---|---|---|---|---|
| `XNU_NATIVE_LEGACY_DISPLAY` | `=y` (:17) | `=y` (:12) | y (`.config:30`) | `build-xnu-4k-baseline.sh:377,382,681` → `-DXNU_NATIVE_LEGACY_DISPLAY`，`NativeLegacyDisplay.cpp`。**两边一致** |
| `XNU_NATIVE_MOBILE_DISPLAY` | `=n` (:22) | **未写** | 未出现 → 默认 `0`（`build-xnu-4k-baseline.sh:372`） | **不是差异**：两边都 0 |
| `XNU_NATIVE_ADRENO` | **未写**（17.7 不开） | 显式 `# not set` (:13) | not set (`.config:12,31`) | 两边都没开。sheng 17.7 出桌面时 GPU 驱动组件在 `[components]` 里但内核 ADRENO 未开 → **佐证：桌面不是靠 GPU 驱动出来的** |
| `XNU_SHENG_PMGR` | `=y` (:8) | `=n` (:45) | n (`.config:63`) | ⚠️ 真差异。消费者 `arch:patches/xnu/sheng-platform-power.patch`（**已在我们 device series `:25`**）+ `build-xnu-4k-baseline.sh:357,371`。dagu 注释：`PMGR shim had never actually been compiled`（`dagu_defconfig:43-45`）。影响 AMFI 的 `No PMGR root` 等待，不是桌面合成 |
| `XNU_BOOT_PROGRESS` | `=y` (:16) | **未写** | — | 默认 `XNU_BOOT_PROGRESS=0`（`build-xnu-4k-baseline.sh:86`）。消费者 `arch:patches/xnu/zzz-boot-progress.patch`（在我们 device series `:28`）+ sheng `package/BootProgress.c:576`（我们没有）。**屏幕阶段条/自检，非桌面** |
| `XNU_ARMVIRT_PLATFORM` | `=n` (:23) | **未写** | — | 默认 0（`:172`）。**不是差异** |
| `XNU_ZONE_PGZ_ALIGNMENT_PROBE` | `=y` (:15) | 未写 | — | 探针，无桌面关系 |
| `XNU_OWNER_*`（AUDIT/TRUST/CACHE_MOUNT/CACHE_STARTUP/BOOT_MANIFEST/DATA_MOUNT/UNION_SYSTEMOS） | 全 `=y` (:6-13) | 全 `=y` (`:23-31,37`) | y | **一致**（dyld shared cache / SystemOS union / Data 挂载链） |
| `XNU_SOURCE_STORAGE` | 17.7 **无**（26/27 才有） | `=y` (:40) | y | dagu 更严格（UFS 窗口签名校验） |
| `XNU_CRYPTO_BOOTSTRAP` | 17.7 无（26/27 `="source"`） | `="prelinked"` (:7) | prelinked | 与桌面无关 |
| `XNU_NATIVE_VIRTIO_BLOCK` / `NATIVE_RAM_BLOCK` / `VERIFIED_ROOT_PROBE` | y | y | y | 一致 |
| `XNU_DT_PANIC_REGION` | `=y` (:14) | `=y` (:19) | y | 一致 |
| `XNU_OWNER_DATA_VOLUME_UUID` | `18AB5557-…` (:18) | `054CA4E3-…` (:39) | 同 dagu | 各自的 Data seed UUID，正确差异 |
| `XNU_NATIVE_VIRTIO_BLOCK_ARCHIVE` / `VERIFIED_ROOT_ARCHIVE` | 各自路径 | 各自路径 + GPU probe 归档 (:52,59,64) | — | 一致性质 |
| `XNU_EXTRA_LD_ARCHIVES` | `""` (:21) | 未写 | — | 空，无影响 |

**结论（块 2）**：defconfig 层只有两个真差异 —— `XNU_SHENG_PMGR`（sheng y / dagu n）和 `XNU_BOOT_PROGRESS`（sheng y / dagu 无）。两者**都不在"桌面/合成"路径上**，且两者的补丁都已在我们 series 里（只是编译开关/板级 .c 缺）。`XNU_NATIVE_ADRENO` 在 sheng 的 17.7 配置里也**没开**，说明 sheng 17.7 出桌面时 GPU 内核驱动同样未启用。

---

## 块 3：sheng `package/` 里与显示 / UI / 用户态相关的全部内容

sheng `package/` 是一个**板级内核对象目录**（编译进内核/归档，不是用户态 plist 集合）。**整个目录里没有任何 `.plist` 文件**（`find package -name "*.plist"` 为空）——sheng 的 launchd 偏好是**运行时用 C 字符串写出来的**，不是静态 plist。

### 3.1 显示路径（我们已有对应物）

| sheng 文件 | 用途 | 我们的对应 |
|---|---|---|
| `package/OfflineGOPComposition.mm` (13.0 KB) | 离屏 GOP 合成 | `UniXNU/drivers/GopFramebuffer/NativeGOPPresenter.cpp` + `UniXNU-dagu/package/DaguDisplayGlue.cpp` |
| `package/OfflineGOPPresentation.mm` (9.0 KB) | 交帧/present | 同上（dagu 用 `build-gop-display-dagu.py --with-presenter`，`board.toml:76,87`） |
| `package/OfflineGOPResources.mm` (11.7 KB) | 资源/几何 | 同上 |
| `package/LegacyDisplayProbe.cpp` (49.5 KB) | 显示探针 + `fb-gpu` 消费者 (`:711`) + SpringBoard 崩溃注释 (`:715`) | dagu 无此文件；dagu 用官方 `NativeLegacyDisplay.cpp` |

> `LegacyDisplayProbe.cpp:715` 的注释提到「SpringBoard found no display and crashed with the presenter attached there, registered or not」——**这是"presenter 注册方式影响 SpringBoard"的唯一参考记录**，我们已按 `--with-presenter` 走官方 presenter。

### 3.2 UI / 进程 / launchd 策略（我们没有）

| sheng 文件 | 关键内容 | 消费者（仅 sheng） | 我们有无 |
|---|---|---|---|
| `package/BootWatchdogPolicy.c` (11.6 KB) | **运行时生成 launchd override plist**（`policy_head`/`policy_tail` 是 plist XML 字面量，`:9-11`）；`policy_watchdogd` 关 watchdogd (`:14`)；`lite_jobs[]` 名单 (`:20-33`)；`PE_builtin_boot_args[]="owner-staged-apps=1 owner-dataprotect=1 disable-jobs=com.apple.cameracaptured sched_preemption_disable_debug_mode=0 interrupt-masked-debug-mode=0 validation_disables=0x11040"` (`:58`) | `lite`、`disable-watchdogd`、`builtin args` | **无该文件** → `lite=1`/`disable-watchdogd=1` 对我们就是**死字符串**，除非移植该 .c |
| `package/BootProgress.c` (83.2 KB) | 屏幕阶段条与 banner；`boot-progress` 消费者 (`:576`)，值只接受 1/2；`:889,1001-1007` 把 SpringBoard/backboardd 的线程/等待链画到屏上 | `boot-progress`、`banner` | **无该文件** |
| `package/BootProcessProbe.c` | `targets[]={"launchd","backboardd","SpringBoard","PreBoard","runningboardd","lsd","keybagd","cfprefsd","containermanagerd","kernel_task"}` (`:36`)；`boot-ui-focus4` 消费者 (`:112`) | `boot-ui-focus4` | **无该文件** → `boot-ui-focus4=SpringBoard` **是死字符串** |
| `package/BootUiTraceProbe.c` (73.2 KB) + `BootUiTraceCore.h`/`BootUiTraceDetails.h`/`BootSpringBoardProfile.h` | SpringBoard/backboardd 的跟踪与 PMU 采样（`BootSpringBoardProfile.h:5` 自称 "opt-in exact sample of SpringBoard's main thread"） | 纯诊断 | **无** |
| `package/KeyStoreProbe.cpp:92` | `offline-key-events` 消费者 | `offline-key-events` | **无** → 死字符串 |
| `package/HidInputProbe.cpp:194,213,240` | `offline-hid-input`、`offline-hid-home` 消费者 + `native_hid_touch_allocate()` | 输入 | **无** → 两个 hid 参数死字符串 |
| `package/ButtonProbe.cpp:2` | `buttons=1` 消费者（Consumer Power/Volume） | `buttons=1` | **无** → 死字符串 |
| `package/BacklightProbe.cpp` + `package/AppleARMBacklight.cpp:2,13,36` | `backlight=1` 消费者，KTZ8866 I2C 背光；`CoreBrightness (backboardd) looks for a backlight service with backlight-control = true` (`:13`) | `backlight=1` | **无** → 死字符串 |
| `package/CpuFreqProbe.cpp` / `BootDiagExport.c:228-232` | `cpufreq=4` 消费者 | `cpufreq=4` | **无**（dagu 有 `build-dagu-gpu-*` 探针，无 CPU 频率） |
| `package/GpuPowerProbe.cpp` (1560+) | `gpu-power`(`:159,2341`)、`gpu-metal`(`:1799`)、`gpu-dcvs`(`:1800`)、`gpu-addon`(`:1361-1362`) 消费者 | 4 个 GPU 参数 | dagu 只有 `DaguGpuPowerProbe.cpp`（P1a 分级探针，默认全关，`board.toml:168-177`） |
| `package/DisplayEnvironmentDiagnostic.cpp` / `DisplayTimingProbe.cpp` / `Framebuffer{Geometry,Power,Protocol}Diagnostic.cpp` / `MobileDisplayProviderProbe.cpp` | 显示诊断 | 纯诊断 | 无 |
| `package/AudioProbe.cpp:745` | 「SpringBoard plays its lock sound…」 | 音频 | 无 |

### 3.3 sheng 的「用户态 / 偏好」落点实际在哪

- **没有静态 plist**：`build-wifi-userspace.py` / `check-bluetooth-runtime.py` / `check-wifi-launchd.py` 只是脚本里**提到** `LaunchDaemons`，产物来自 `[payload.runtime]`（`board.toml:62-81`：`wallpapers`、`appsync`、`launchd_job_environment` 等）。
- **`[payload.runtime]` 在 17.7 override 被整表 `remove`**（`board.toml:188`），macOS override 也 remove（`:286`）。即：**sheng 在 17.7 上出桌面这件事，与 `[payload.runtime]` 的任何键（wallpapers / appsync / launchd_job_environment）都无关** —— 17.7 根本没有这张表。
- `launchd_job_environment."com.apple.iconservices.iconservicesagent"` 的 `FORCE_SOFTWARE_RENDERER` / `CI_ENABLE_METAL_GPU`（`:83-85`）**只存在于 27 profile**，且 17.7 被 remove。加上它是 iOS 17+ 才引入的 Metal-CI 变量（`iconservicesagent` 的 `CI_*` 环境变量在 17.7 的用户态里是否有读取方**待验证**）。→ **对我们（17.7）来说是死字符串，不要加**。

---

## 块 4：官方 `device-records` 里"出桌面需要什么"

来源：`UniXNU/docs/.vitepress/device-records/*.toml`（150 个设备记录）与 `docs/devices/*.md`、`docs/zh/devices/*.md`。以下按"配置项 → 桌面"的因果强度排序，**每条带文件:行号**。

### 4.1 ★ 最强对照实验：`/chosen/display-scale` 是"桌面出不出现"的总闸门

| 出处 | 原文摘录 |
|---|---|
| `dby-w09.toml:185` | "**Scale is the gate that decided everything**: preferredScale 0 makes the unchanged `-[FBSDisplayMode _initWithWidth:height:preferredScale:]` trap, **SpringBoard never finishes and the render server ignores the panel**. Publishing `/chosen display-scale` with `unit-scale=1` closed it." |
| `dby-w09.toml:179` | inputs 列表："Panel mode published through `/chosen display-scale`" |
| `nx769j-xwsjjctz.toml:269` | "FrontBoard asserted \"FBSDisplayMode cannot be configured as requested\" with scale 0 at any canvas size. FrontBoard takes the scale from `CADisplayMode.preferredScale`, QuartzCore from MobileGestalt `main-screen-scale`, and MobileGestalt from `/chosen/display-scale`, which iBoot normally writes." |
| `nx769j-xwsjjctz.toml:267` | "The OS profile sets `/chosen/display-scale = 3` and `display-rotation = 0`." |
| `e5.toml:571` | "R96 adds only `chosen display-scale=1` (board policy 2d171af), retains the exact CI350 kernel and Data, and returns after about 665 s **without a retained SB breakpoint snapshot, SB crash line or panic**." ← 纯"只加一个属性"的对照实验 |
| `mondrian-zxbmsl160918.toml:87` | "Board-level `chosen display-scale=3` adapted from XTOM0706 9d1a14f…" |
| `zizhan.toml:110` | "ADT `display-scale=2` and `artwork-scale-factor=2` (1080x958 points)." |
| `asteroids-filipnavara.toml:17` | "The UI scale is one whole number (`LegacyDisplayProbe.cpp` publishes `/chosen display-scale`, 2 today = 540 points)" |

**我们的现状**：`dagu board.toml:281` 已有 `"display-scale" = 2`（1600×2560 → 800×1280 点），OS profile 另有 `artwork-scale-factor = 2`（`profiles/os/ipados-17.7.11-21H461/profile.toml:85`）。**这一项已闭合** —— 与 `plans/DISPLAY/STATUS.md` §二.1 记录一致。

### 4.2 `kern.maxvnodes` 与 vnode jetsam 杀守护进程

| 出处 | 原文摘录 |
|---|---|
| `devices/evb10.md:243` | "A 256 MiB Data volume ran out of space (ENOSPC) and stalled SpringBoard; 512 MiB was enough **to reach the lock screen**, 2048 MiB is the configured size. **vnode jetsam killed daemons until `/defaults/kern.maxvnodes` was set to 66560**, which the OS profile now provides." |
| `evb10.toml:17` | "The `[adt.defaults.u32]` table of board.toml must carry `sleep-disabled = 1` and `vmm-present = 1`; **the OS profile only supplies kern.maxvnodes**." |
| `sheng board.toml:136-138` | "The kernel is built with CONFIG_VNODES=1024 (xsmall), so desiredvnodes clips to 1024; **the desktop keeps about 1950 vnodes live and vnode jetsam then kills daemons several times a second**." ← sheng 为此改到 78848 |
| `apollo.toml:54` / `apollo-ehgemus.md:54` | "TOML keys with a dot (`kern.maxvnodes`) must be quoted in the profile's `[adt]` tables, or they become nested tables and the ADT generator fails." |
| `nx769j-xwsjjctz.md:733` | 该板把 `kern.maxvnodes` 改成自己的 10000（"rather than 66560"） |

**我们的现状**：profile 自带 `"kern.maxvnodes" = 66560`（`profile.toml:104`），dagu 未覆盖 → **拿到 66560**。sheng 只是按自己 4864 MiB 内存调到 78848。**不是缺失项**，但 sheng 的注释给出一个关键量级：桌面稳态 ≈1950 vnodes。**待验证**：dagu 的 `CONFIG_VNODES` 有效值是否 1024（sheng 注释说 xsmall）；若 dagu 也是 1024 且 66560 未被 XNU 读到，则同款 jetsam 会以"守护进程每秒被杀"的形式表现——与"桌面不出"可区分。

### 4.3 桌面**不需要 GPU**（排除方向）

| 出处 | 原文摘录 |
|---|---|
| `sheng board.toml`（17.7 override `:174,177`） | 组件含 `Adreno740/AdrenoMetal`，但 `configs/sheng_defconfig` **没有** `CONFIG_XNU_NATIVE_ADRENO`（只有 26/27/macos defconfig 才有 `=y`） |
| `sheng.toml:38` | "Boot 50d4021e7 with `lite=2` recorded no iconservicesagent PID… **All app icon artwork was missing from the photographed Home Screen and Dock**" ← 17.7 上桌面已出，只是图标缺 |
| `sheng.toml:57` | "On cold-cache boot 41ee75ce, **the Home Screen displayed complete Settings and App Store icons**… All 488 GPU submissions from iconservicesagent PID 139 retired." ← 图标走 GPU 提交 |

**结论**：sheng 17.7 的桌面是 **CPU copy 路径**出的；GPU 只影响图标/动画质量。这与 `plans/DISPLAY/FRAME-STALL-NOTES.md` §4.4（引 `alioth:300,376`）一致 —— **GPU 方向排除**，与"桌面不出"无关。

### 4.4 显示器的其它配置项（多板一致的 bring-up 配方）

| 出处 | 原文摘录 |
|---|---|
| `sirius-huajifruit.toml:320` | "board.toml enables `offline-legacy-register=1, offline-legacy-gop=1, offline-legacy-unit-scale=2, offline-legacy-pm=1, offline-legacy-phase=4, and **artwork-display-gamut=sRGB**" ← 把 gamut 与 legacy 参数并列成一套显示配方 |
| `aston.toml:199` / `sheng-111027866.toml:182` / `sheng-fft-infra.toml:110` / `gts7xlwifi.toml:95` / `apollo-ehgemus.toml:87` | 同一条：`artwork-display-gamut = sRGB`（有的板再加 `sheng-vsync=120`、`sheng-dpu-scanout=2`） |
| `j716f.toml:149` | "Enabled GopFramebuffer, `CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`, **`display-scale = 2`**, `sheng-vsync=60`, `sheng-fb-gpu=1`, and `sheng-backlight=1` in board.toml with `backlight-control = true` on display0." ← **同尺寸平板用 vsync=60** |
| `opi5plus.toml:321` / `opi5plus.md:668` | "`[adt]` supplies defaults (sleep-disabled, vmm-present), **product (model "xunlong,orangepi-5-plus", thin-bezel) and buttons (hold/voldown/volup, home-button-type 2)**" |
| `piano-donyanchen.toml:125` | "`[adt.buttons.strings] button-names = [hold, voldown, volup]`; `[adt.buttons.u32] home-button-type = 2`" |
| `sirius-dddqmmx.toml:295` / `sirius-dddqmmx.md:358` | "board.toml writes `[adt.buttons]` with hold, voldown, volup and `home-button-type = 2`" |

→ `thin-bezel` + `[adt.buttons]` 是**多块板的标配 bring-up 项**（opi5plus/piano/sirius/sheng），不是 sheng 独有的怪招。但**没有任何一条记录把 buttons/thin-bezel 与"桌面能不能出"直接挂钩**（都是列在配置清单里）→ 对桌面影响**参考未覆盖**。

### 4.5 "未到桌面"的记录里，归因到配置的极少

对 181 条"no desktop / did not reach the desktop / black screen"记录做过筛选（`grep -iE "board.toml|adt|chosen|config"`）：**一条都没有**把未到桌面归因到 `board.toml`/ADT/plist。已归因的样本都是驱动/时序问题，例如：
- `sheng.toml:356`："A further metal-flow=1 boot did not reach the desktop: backboardd stopped at 4 commits about 81 s after the boot marker… **No stacks were captured, so its cause is unknown**."
- `aston.toml:313` / `sheng-111027866.toml:335`：同一条 metal-flow=1 记录。

**这条负面证据很重要**：官方 150 个设备记录里，"配置层改一个键就出桌面"的先例**只有 `display-scale` 一例**（`dby-w09:185`、`e5:571`、`nx769j:269`），而我们已经加了。

---

## 块 5：消费者验证矩阵（sheng 有、dagu 无的每一项）

判定口径：
- ✅ = 我方树（`UniXNU` 官方共享代码 / `UniXNU-dagu` 板级）里有**代码**读它；
- ❌ = 只有 sheng 自己的 `package/*.c*` 读它（我们没有那份文件）→ **死字符串，不要加**；
- ⚠️ = 消费者在我方树，但需要额外条件（另一份代码 / 另一个 defconfig 开关）；
- 待验证 = 未找到读取方（可能在 `component:ArmCpu` 等外部组件源码里，未纳入 grep 范围）。

### 5.1 kernel_args

| 参数 | sheng 17.7 | dagu | 消费者证据 | 判定 |
|---|---|---|---|---|
| `staged-apps=1` | 有 (`:180`) | **无** | **`UniXNU/patches/xnu-12377/zzy-staged-system-apps.patch:256`** `PE_parse_boot_argn("staged-apps",…)`；该补丁在 `profiles/arch/arm64e/patches/xnu/series:61` → dagu 的 `arch:` 层**已应用** | ✅ **能加**（补丁已在树上，只差传参） |
| `no-lc=1` | 有 (`:180`) | **无** | **`UniXNU/patches/xnu-12377/zzyc-owner-skip-launch-constraints.patch:26`** `PE_parse_boot_argn("no-lc",…)`；arch series `:53` | ✅ **能加** |
| `offline-apfs-load=1` | 有 (`:180`) | **无** | **`UniXNU/patches/xnu-12377/offline-component-load-probes.patch:25`**；arch series `:43` | ✅ **能加** |
| `offline-mobile-graphics-load=1` | 有 | 有 | 同上补丁 + `DaguDisplayGlue.cpp` | 一致 |
| `offline-mobile-graphics-client=1` | **有** (`:180`) | **无** | 同上补丁（`offline-component-load-probes.patch`） | ⚠️ **能加但有前提**：dagu 无 `AppleMobileGraphicsNub` 的 client 侧；补丁在树上 |
| `offline-legacy-*`（register/gop/unit-scale/pm/validate/transfer/cpu-present/phase） | 有 | **有**（`board.toml:180-189`，除 `unit-scale`） | `UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp` | 已有；**`offline-legacy-unit-scale` sheng=2 / dagu 未写**（默认值见 `NativeLegacyDisplay.cpp`） |
| `vsync=120` (+`vsync-fixed=1`) | 120 / 无 fixed | **60 / `vsync-fixed=1`** | `NativeLegacyDisplay.cpp` | ⚠️ 取值差异。`j716f.toml:149` 同尺寸平板用 `vsync=60`；`e5` 记的同款"合成器停在几十帧"故障根因是 vsync/FrameInfo 传输（见 `plans/DISPLAY/FRAME-STALL-NOTES.md` §4.1）。**参考未说明取值依据**，标「待验证」 |
| `disable-watchdogd=1` | 有 | 无 | ❌ 仅 `sheng/package/BootWatchdogPolicy.c:98` | ❌ 死字符串（需移植该 .c） |
| `lite=1` | 有 | 无 | ❌ 仅 `sheng/package/BootWatchdogPolicy.c:21-33` | ❌ 死字符串 |
| `boot-progress=2` | 有 | 无 | ❌ 仅 `sheng/package/BootProgress.c:576`；我方 `XNU_BOOT_PROGRESS` 默认 0（`build-xnu-4k-baseline.sh:86`） | ❌ 死字符串（且需 `CONFIG_XNU_BOOT_PROGRESS=y` + BootProgress.c） |
| `banner=0` | 有 | 无 | ❌ 仅 `sheng/package/BootLog.c:3,60-61` | ❌ 死字符串 |
| `boot-ui-focus4=SpringBoard` | 有 | 无 | ❌ 仅 `sheng/package/BootProcessProbe.c:112` | ❌ 死字符串 |
| `offline-hid-input=1` | 有 | 无 | ❌ 仅 `sheng/package/HidInputProbe.cpp:194` | ❌ 死字符串 |
| `offline-hid-home=1` | 有 | 无 | ❌ 仅 `sheng/package/HidInputProbe.cpp:213` | ❌ 死字符串 |
| `offline-key-events=1` | 有 | 无 | ❌ 仅 `sheng/package/KeyStoreProbe.cpp:92` | ❌ 死字符串 |
| `buttons=1` | 有 | 无 | ❌ 仅 `sheng/package/ButtonProbe.cpp:2` | ❌ 死字符串 |
| `backlight=1` | 有 | 无 | ❌ 仅 `sheng/package/AppleARMBacklight.cpp:2,13` + `BacklightProbe.cpp` | ❌ 死字符串 |
| `touch=4` / `touch-hid=1` | 有 | 无 | ❌ `sheng/package/HidInputProbe.cpp:240`（`native_hid_touch_allocate()`）+ `component:ShengHidInput`（7.7 的 `board.toml:171` 有，dagu 无） | ❌ 死字符串（需 `ShengHidInput`/`ShengNovatekTouch` 组件） |
| `cpufreq=4` | 有 | 无 | ❌ `sheng/package/CpuFreqProbe.cpp` / `BootDiagExport.c:228-232` | ❌ 死字符串 |
| `gpu-power=9` / `gpu-metal=1` / `gpu-dcvs=1` / `gpu-addon=1` | 有 | 无（dagu 只有 `dagu-gpu-*` 探针，默认全关） | ❌ `sheng/package/GpuPowerProbe.cpp:159,1799,1800,1361-1362` | ❌ 死字符串（需 `Adreno740`/`AdrenoMetal` 组件；**且 sheng 17.7 内核里 `CONFIG_XNU_NATIVE_ADRENO` 未开**） |
| `pmgr=2` | 有 | **无** | `UniXNU/scripts/unixnu/payload.py:71-87`：**若 DT 声明 `vmm-present` 则整段检查直接 return**；dagu 有 `vmm-present=1`（`board.toml:284`） | ➖ **不需要**（构建期校验被绕过；`CONFIG_XNU_SHENG_PMGR=n` 也不链接 `sheng_pmgr_run`） |
| `appsync=1` | 仅 27 profile | 无 | `UniXNU/scripts/build-boot-runtime.py:391`（只吃 `[payload.runtime]`，17.7 两边都没有该表） | ❌ 对 17.7 死字符串 |
| `ml-timeout-lock-panic-scale=40` | 有 | 无 | 我方树无任何代码匹配（仅 `zizhan.toml/.md` 文档提到） | 待验证（大概率死字符串） |
| `aks=1` | 有 | 无 | 未在我方 grep 范围找到读取方；`AppleKeyStoreState` 组件 dagu 未选 | 待验证 |
| `smp=1` / `armcpu-spi-ipi=1` | 有 | 无 | 消费者应在 `component:ArmCpu`（外部组件源码，未纳入 grep） | 待验证 |
| `debug=0x14e` / `kt_fixed_zones=120` | 有 | 无 | XNU 原生调参 | 待验证（参考未说明与桌面关系） |
| `-no_slto_panic` | 有 | 无 | XNU 原生 | 待验证 |
| `wifi=5` | 有 | 无 | ❌ sheng `WcnPower.h`/`Wifi*` 系列（dagu 无 WiFi 驱动） | ❌ 死字符串 |
| `native-ufs-root=1` / `data-persist=2` / `-apfs_shared_datavolume` / `log=1` | 有 | **有** | `ShengUfs` / XNU | 一致 |
| `msgbuf=1048576` / `native-ufs-diagnostics=1` / `offline-legacy-retire=1` | 无 | **dagu 有** | `BootLog.cpp` / `NativeLegacyDisplay.cpp` | dagu 独有，无碍 |

### 5.2 ADT / board.toml 键

| 键 | sheng | dagu | 消费者证据 | 判定 |
|---|---|---|---|---|
| `[payload.adt] persistent_data = true` | 有 (`:97`) | **无** | **`UniXNU/scripts/unixnu/devicetree.py:359-360`**：`if data and not options.get('persistent_data'): chosen.append(('ephemeral-storage', 1))`；另 `payload.py:241-242`（`--persistent-data` 传给 ADT 工具） | ✅ **能加（纯配置）**：不加 ⇒ 镜像里**多出 `/chosen/ephemeral-storage = 1`**。XNU 运行期读取方**待验证**（在 `bsd/` 源码里 grep `ephemeral` 无命中） |
| `artwork-display-gamut = "sRGB"` | 有 (`:122`) | 无（继承 profile 的 **P3**，`profile.toml:79`） | 纯 ADT 属性（无脚本消费者）；多板配方 `sirius-huajifruit.toml:320`、`aston.toml:199`、`sheng-111027866.toml:182`、`gts7xlwifi.toml:95`、`apollo-ehgemus.toml:87` | ✅ **能加（纯 ADT）**，预期只影响色彩，不决定桌面出现 |
| `[adt.product] model = "J120AP"` | 有 (`:121`) | **无该表** | 纯 ADT；`opi5plus.toml:321` 同样写 model | ✅ 能加（参考系列里 sheng 各板都写）；与桌面关系**参考未覆盖** |
| `[adt.product.u32] thin-bezel = 1` | 有 (`:126`) | 无 | 纯 ADT；`opi5plus.toml:321`、`orangepi5.toml:17`、`piano-donyanchen.toml:125` 相邻配置 | ✅ 能加；与桌面关系**参考未覆盖** |
| `[adt.buttons]`（compatible/device_type/button-names/home-button-type=2） | 有 (`:146-158`) | **完全没有** | 纯 ADT（`devicetree.py` 泛型发射，故 grep 无脚本消费者）；`opi5plus.toml:321`、`piano-donyanchen.toml:125`、`sirius-dddqmmx.toml:295` | ✅ 能加；**但要清醒**：dagu 无输入驱动（无 `ShengHidInput`），该节点本身不产生按键事件 |
| `kern.maxvnodes` | 78848 (`:138`) | 无（用 profile 的 **66560**，`profile.toml:104`） | 纯 ADT（XNU 读 `/defaults/kern.maxvnodes`） | ➖ **不缺**；`evb10.md:243` 的量级证据保留 |
| `kernel-ctrr-to-be-enabled = 0` | 有 (`:144`) | 无 | XNU 读 `/chosen`；sheng 注释：SoC 无 CTRR | 待验证（SM8250 是否有 CTRR 未知） |
| `display-scale = 2` | **无** | **有** (`:281`) | MobileGestalt ← `/chosen/display-scale` | ✅ 已闭合（我方多一项） |
| `debug-enabled = 1` | 无（`certificate-*` 系） | **有** (`:275`) | `pexpert/arm/pe_init.c`（dagu 注释 `:264-267` 给出 `:475-492`、`:606-620`） | ✅ 已闭合 |
| `[payload.adt] owned_memory_size` | `0x130000000` | `0x100000000` | `DarwinBoot` / `devicetree.py` | 各自内存在范围内；`evb10.md` 记录内存不足会拖 SpringBoard |
| `[bootimg] dtb_node` / `splash_region` | 有 | 无 | 固件侧 | 待验证 |
| `[adt.chosen]` 表本身 | 有 `kernel-ctrr-*` | 有 6 项 | — | dagu 更全 |

### 5.3 组件 / defconfig

| 项 | sheng 17.7 | dagu | 消费者 | 判定 |
|---|---|---|---|---|
| `component:Adreno740` / `AdrenoMetal` | 在 `[components]` (`:171`) | 无 | `UniXNU/drivers/Adreno740`,`AdrenoMetal` | ⚠️ 需 GPU 内核驱动 + `CONFIG_XNU_NATIVE_ADRENO`；**sheng 17.7 内核也没开** → 与桌面无关 |
| `AppleKeyStoreState` | 有 | 无（用 `VerifiedRoot`/`SoftwareAES`） | `UniXNU` 组件 | ⚠️ 需组件移植 |
| `ShengPreflight` | 有 | 无 | 板级组件 | ⚠️ 需组件移植 |
| `ShengHidInput` / `ShengNovatekTouch` | 有 | 无 | 输入驱动 | ⚠️ 需驱动移植（触控按 `STATUS.md` 本来就没开始） |
| `CONFIG_XNU_SHENG_PMGR` | `=y` | `=n` (`dagu_defconfig:45`) | `arch:patches/xnu/sheng-platform-power.patch`（**已在 device series `:25`**）+ `build-xnu-4k-baseline.sh:357,371` | ⚠️ **打开需要 shim 真的编进内核**：`build-sheng-platform-power-dagu.py` 已在 `archives`（`board.toml:67`）但 dagu 注释称从未编译成功 |
| `CONFIG_XNU_BOOT_PROGRESS` | `=y` | 无（默认 0） | `zzz-boot-progress.patch`（device series `:28`） | ⚠️ 打开需要板级 `BootProgress.c`（我方无） |
| `CONFIG_XNU_NATIVE_ADRENO` | **未开** | 未开 | — | ✅ 一致 |

---

## 块 6：结论

### 6.1 一句话

在**配置层**，dagu 与 sheng（同为 `ipados-17.7.11-21H461`）真正"差一项就可能导致桌面不出"的候选**只剩 3 项**：`/chosen/ephemeral-storage`（由缺 `persistent_data` 自动注入）、`staged-apps=1`、`no-lc=1`。
而**已被官方记录证明是总闸门的那一项（`display-scale`）我们已经有了**；150 份设备记录里也**没有第二例**"改一个配置键就出桌面"。

### 6.2 ✅ 有依据且能加（按优先级）

| 优先级 | 项 | 依据 | 我们的现状 | 预期影响 |
|---|---|---|---|---|
| **P1** | `[payload.adt] persistent_data = true` | sheng `board.toml:97`；生成器 `UniXNU/scripts/unixnu/devicetree.py:359-360`（不设即写 `/chosen/ephemeral-storage=1`）、`payload.py:241-242` | dagu 未设 ⇒ 镜像里**确实带** `ephemeral-storage=1` | 去掉"存储是易失的"这一声明。影响面：APFS/偏好/缓存按持久处理；**XNU 侧读取方待验证**（`bsd/` 无 `ephemeral` 字符串），因此**不足以单独解释"桌面不出"** |
| **P2** | `staged-apps=1` | sheng `:180`；消费者 `UniXNU/patches/xnu-12377/zzy-staged-system-apps.patch:256`；补丁在 arch series `:61`（我们已应用） | 补丁在、参数没传 → 功能默认关闭 | 在 launchd 前把 staged 系统应用视图装进 Data 的 `/private/var/staged_system_apps`。影响**桌面上的应用/图标可见性**（`sheng.toml:38` "Home Screen…icon artwork missing"），不决定桌面框架是否出现 |
| **P3** | `no-lc=1` | sheng `:180`；消费者 `zzyc-owner-skip-launch-constraints.patch:26`；arch series `:53` | 补丁在、参数没传 | 跳过 launch constraints 判定，减少守护进程/应用启动被拦的概率；**不产生帧** |
| P4 | `artwork-display-gamut = "sRGB"` | sheng `:122`；profile 默认 P3（`profile.toml:79`）；多板配方 | dagu 用 P3 | 色彩映射；与"出不出桌面"无关 |
| P5 | `[adt.product] model` / `thin-bezel` / `[adt.buttons]` | sheng `:120-158`；`opi5plus.toml:321`、`piano-donyanchen.toml:125`、`sirius-dddqmmx.toml:295` | dagu 全无 | 设备身份/外观/按键节点；**参考未覆盖它们与桌面出现的关系**，且无输入驱动时按键不生效 |
| P6 | `offline-mobile-graphics-client=1` | sheng `:180`；`offline-component-load-probes.patch` | dagu 无 | 客户端侧 graphics 组件加载；dagu 无对应 client 组件，**加前需确认** |

### 6.3 ⚠️ 有依据但需配套代码（不要只加参数）

| 项 | 需要的配套 |
|---|---|
| `lite=1` / `disable-watchdogd=1` | 移植 `package/BootWatchdogPolicy.c`（运行时生成 launchd override plist，`:9-11,98`），并接到 `native_source_storage_start()`（`UniXNU/scripts/build-sheng-source-storage.py:215` 提到该策略由 BootProgress 携带） |
| `boot-progress=2` / `banner=0` | 移植 `package/BootProgress.c` + `CONFIG_XNU_BOOT_PROGRESS=y`（`build-xnu-4k-baseline.sh:86`）；仅为屏幕阶段条，不参与合成 |
| `boot-ui-focus4=SpringBoard` | 移植 `package/BootProcessProbe.c`（`:112`）；纯诊断 |
| `touch=4` / `touch-hid=1` / `buttons=1` / `backlight=1` / `offline-hid-*` / `offline-key-events` | 移植 `ShengHidInput`/`ShengNovatekTouch`/`ButtonProbe.cpp`/`BacklightProbe.cpp`/`KeyStoreProbe.cpp` |
| `gpu-power/gpu-metal/gpu-dcvs/gpu-addon` | 移植 `Adreno740`/`AdrenoMetal` + `GpuPowerProbe.cpp`；**sheng 17.7 内核同样未开 `CONFIG_XNU_NATIVE_ADRENO`** |
| `CONFIG_XNU_SHENG_PMGR=y` | `build-sheng-platform-power-dagu.py` 从未编译成功过（`dagu_defconfig:43-45` 注释）；开之前先让 shim 产出 `libShengPlatformPower.a` |
| `cpufreq=4` / `wifi=5` / `aks=1` | 各自驱动组件（CpuFreqProbe / WcnPower / AppleKeyStoreState） |

### 6.4 ❌ 死字符串（不要加）

`FORCE_SOFTWARE_RENDERER` / `CI_ENABLE_METAL_GPU`（`[payload.runtime.launchd_job_environment]`，只 27 profile，17.7 被 `remove`，我们也没有 `[payload.runtime]`）；
`appsync=1`（同上）；
`ml-timeout-lock-panic-scale=40`（我方树零代码匹配）；
`pmgr=2`（`payload.py:71-87`：`vmm-present` 已让该校验整段 return）；
`dpu-scanout`（sheng 17.7 自己也没有；我们没有 `dpu` 直扫路径）；
以及 6.3 里所有"只有 sheng `package/*.c*` 读"的参数 —— **在配套代码移植之前，加了只是零消费者的字符串**。

### 6.5 明确的不构成原因（已排除）

- `kern.maxvnodes`：profile 已给 66560（`profile.toml:104`），sheng 只是调到 78848。
- `display-scale` / `debug-enabled`：我们**比 sheng 17.7 更全**。
- GPU / Metal：`sheng_defconfig` 未开 `CONFIG_XNU_NATIVE_ADRENO`；`sheng.toml:57` 与 `alioth` 记录表明桌面由 CPU copy 路径出帧。
- `CONFIG_XNU_NATIVE_MOBILE_DISPLAY`：两边都是 0（`build-xnu-4k-baseline.sh:372` 默认值）。
- 驱动路径（已知前提，不重复）。

### 6.6 参考未覆盖 / 待验证（不许拍脑袋）

1. `ephemeral-storage` 在 XNU 12377 里的读取方——`bsd/` 源码 grep 无命中，未定位。
2. `vsync=60`(dagu) vs `vsync=120`(sheng 17.7)：面板实际刷新率与取值关系，参考未说明（`j716f.toml:149` 用 60）。
3. `[adt.buttons]` / `thin-bezel` / `model` 与"桌面出现"的因果关系——没有任何一条设备记录建立这个联系。
4. `offline-legacy-unit-scale` dagu 未显式设置（sheng=2），默认值需读 `NativeLegacyDisplay.cpp`。
5. `CONFIG_VNODES` 在 dagu 的有效值（sheng 注释说 xsmall=1024）。

---

## 附：核查命令（只读，可复现）

```bash
# 消费者
grep -rIn --include=*.c --include=*.cpp --include=*.h --include=*.py --include=*.patch \
  --exclude-dir=out --exclude-dir=tree "staged-apps\|no-lc\|offline-apfs-load" \
  ~/Desktop/work/unixnu-dagu-3/UniXNU{,-dagu} | grep -v /docs/
# 有效期（风险项）
grep -n "persistent_data\|ephemeral-storage" UniXNU/scripts/unixnu/{devicetree,payload}.py
# 有效 .config
grep -E "LEGACY_DISPLAY|ADRENO|SHENG_PMGR" UniXNU-dagu/out/dagu/*/*/.config
# profile 提供的 ADT
sed -n '60,110p' UniXNU/profiles/os/ipados-17.7.11-21H461/profile.toml
```


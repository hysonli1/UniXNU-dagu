# 显示 + 触控：差异报告（对 `UniXNU-dagu/docs/PLAN-BASE-DRIVERS.md` §3/§4 与 `docs/research/display.md`、`docs/research/touch.md`）

> 角色：独立核对与补充，**不重写原计划**。原文档的骨架（优先级、三步判据、FDT 实测硬件值）经核对基本正确；本文件只列**冲突/修正、缺失但必要、新确认事实**。
> 取证时间 2026-11-18，全部来自 Mac 只读工作区 `/Users/mymac/Desktop/work/unixnu-dagu-3/`（`UniXNU/`、`UniXNU-dagu/`、`uefi-dagu/`）与官方站 `unixnu.com/porting/{display,input,migration}`。行号均指本机 checkout。
> 未在本机核实的项一律标 ❓，未凭空补 API 名。

---

## A. 与原文档冲突 / 需要修正的结论

### A1（重要）「不要选 `ShengHidInput` 组件，因为 `build-sheng-hid-input.py` 依赖 sheng 才能产出的 prelink candidate」
**他们说**（`touch.md:49`、`PLAN` §4「现成资产/改动清单」）：该 builder 依赖 sheng 的 candidate，所以必须把 `NativeHidInput.cpp` 拷进设备仓库、自写 `build-dagu-hid-input.py`。

**我查到**：不成立。`UniXNU/scripts/build-sheng-hid-input.py:24-30` 只在
`build/xnu-prelink/native-owner-ufs-cpu-desktop-v9-hid-init-candidate.macho` 不存在时，回退到 `glob('native-owner-ufs-cpu-desktop-*-candidate.macho')` 取最新一个；唯一的资格判据是 `plan['original_executable_sha256']['com.apple.iokit.IOHIDFamily'] == HID_TEXT_SHA`（`:22-23`，`7e4c5104…`）——**该哈希由 kernelcache（OS profile）决定，不由设备决定**。dagu 与 sheng 同为 `ipados-17.7.11-21H461`，所以同一份 candidate 哈希即可通过；dagu 的 `tree/kits/XnuPrelink` 符号链接已经存在（`out/dagu/ipados-17.7.11-21H461/dagu/tree/kits/`）。
⇒ **可以复用官方 `build-sheng-hid-input.py`**，不必自写。真正缺的只有 candidate 本身（见 B1）。
（保留结论的一半理由仍成立：`component:ShengHidInput` 的 recipe 在 **archive 阶段**就会调用该 builder，因此同样撞 B1 的冷启动问题；另外 `components.toml:157` 的 `dependencies=["ShengNovatekTouch"]` 只是顺序元数据，不会自动编译 Novatek。）

### A2（重要）`touch.md:51`「IOHIDFamily 地址需按 dagu kernelcache 重算」
**我查到**：同一 OS profile 下不需要、也不允许重算。`build-sheng-hid-input.py` 的 207 槽 vtable 地址（`vptr=0xfffffff005d045c0`，`:33`）、构造函数/handleStart/handleReport 指令字节（`:36-42`）都是**对 kernelcache 的绝对断言**；`audit-mobile-graphics-legacy.py:14` 同理硬编码 `FAMILY_TEXT_SHA='2e044ee6…'`。换一个 kernelcache 只会让这些校验**失败**，不会"重算出新值"。`touch.md` 自己记的「fuxi 实测与 sheng 相同」正是这条规则的证据。
⇒ dagu 的 ABI 常量可以按 sheng 的值直接抄（显示 `build-gop-legacy-display.py` 的 15 个硬编码地址同理，见 C8），前提是 candidate 由**同一 kernelcache** 预链接产出。

### A3 `research/display.md:57` / `PLAN` §3 风险「`0x9C000000` 在 bank0，XNU 能否映射未验证」（等级：高）
**我查到**：这条风险已经被现状部分证伪。`osfmk/console/video_console.c:2885-2889`（dagu 已打过 `dagu-video-physical.patch` 的树）在 `makeMapping==TRUE` 时执行
`newVideoVirt = ml_io_map_unmappable(v_physaddr, round_page(h*rowBytes), VM_WIMG_WCOMB)`，而 dagu 现在**每个 boot 都在跑这条**（kprintf 控制台），并没有 panic。所以：
- 「kprintf 控制台能初始化并写像素」⇒ `ml_io_map_unmappable` 能映射 bank0 的 `0x9C000000`（6400×2560 ≈ 15.6 MiB）。
- 仍未证的只是 **GopFramebuffer 的 IOMemoryDescriptor 路径**（`mapDeviceMemoryWithIndex(0)`，见 A4）。
⇒ 风险等级从「高：不可映射」降为「待测：IOMemoryDescriptor 是否覆盖/长度是否精确」。

### A4 `research/display.md:15,42` 的「190 槽 ABI，缺一即 `unclassifiedNNN()` panic」+「provider 必须 physicalAddress==v_baseAddr」
**我查到**：数值对（358 槽 vtable 中家族自有槽为 168..357，共 **190**），但两点需要修正/补全：
1. 「缺一即 panic」只对 **9 个 pure-virtual** 成立：`[211,213,245,246,306,307,337,338,345]`（`audit-mobile-graphics-legacy.py:41` 断言 `pure==[...]`；对应 `build-gop-legacy-display.py:60-61` 的 `NATIVE_LEGACY_LEAVES`，7 个 leaf + 2 个由基类实现）。其余 181 槽必须是**原始**实现或原生继承，板级不许重写：脚本硬性断言 owned 集合恰为 `0,1,7,14,84,86,87,141,155,184,188,288,290,296,301`（`build-gop-legacy-display.py:130-135`）。「190 槽全自己实现」是误读。
2. provider 契约我用源码复核了一致：`NativeLegacyDisplay.cpp:999-1002` 要求 `mapping->getVirtualAddress() && mapping->getPhysicalAddress()==video.v_baseAddr && mapping->getLength()==v_rowBytes*v_height`。**并且**这一条与 `dagu-video-physical.patch` 不冲突（见 C6/C7）：`PE_current_console` 返回的是 boot-args 的 `PE_state.video` **原样**，映射后的 VA 只存进 `video_console.c` 自己的静态 `vinfo`。⇒ **该补丁既不必替换、也不会被替换**，答题 1 的结论是「共存」。

### A5 `PLAN` §3「sheng 的 `build-gop-legacy-display.py` 不在本机，需从 GitHub 取（唯一外部依赖）」
**我查到**：已取到（349 行，MAC `/tmp/sheng-gop.py`），但它远不止"外部依赖"：脚本把 **IOMobileGraphicsFamily 的原始地址硬编码**（构造函数 `0xfffffff0057865cc`、D2 `0xfffffff005786618`、`gMetaClass 0xfffffff006b35940`、`__ZTV=legacy_vptr-16`；另有 7 个 IOSurface getter 地址与 vsync 发送器 `0xfffffff005796720`，均带指令字节校验）。这些常量与 A2 同理，**OS profile 级、跨设备相同**，"按 dagu 重算"没有意义（校验会拒绝不同值）。

### A6 `touch.md:36` 把 sheng 的中断写法当作模板（`armcpu_spi_attach` + `flags 0x2001`）
**我查到**：sheng 走的是 GENI **I2C** 的 `armcpu_spi_attach(32+kSpi[n], …)` 挂中断（`AppleARMBacklight.cpp:263-267`）；dagu 触摸是 **QUPv3 SPI + GPIO 39 上升沿**，中断归属是 TLMM 而非 GENI SE，**不能照抄 `32+SE` 编号**。`touch.md` 正文已正确指出 bus 不同，但"中断照抄 sheng"的措辞需改。

---

## B. 原文档缺失、但落地必需的内容

### B1（最大缺口）冷启动顺序：没有 prelink candidate 就**先失败**，需要的是一条 bootstrap 通道
- 事实：`[kernel] archives` 里的脚本在 **prelink 之前**运行；而显示/ HID 两个 builder 都要求 `tree/build/xnu-prelink/*candidate.macho` 已存在（`audit-mobile-graphics-legacy.py:13-19`、`build-sheng-hid-input.py:24-30`）。
- 现状：`out/dagu/ipados-17.7.11-21H461/dagu/tree/build/` 下 **没有 `xnu-prelink/`**（`ls build/` 只有 armcpu…verified-root*、xnu；`build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837` 已存在）。
- 后果：一打开 `CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y` 并把显示脚本加进 archives，第一次构建就会在 archive 阶段 `No reference candidate available` 硬失败。
- 参照解法（alioth 实证，`docs/.vitepress/device-records/alioth-bangbang0822.toml:74`）：加 `configs/<board>_bootstrap_defconfig`，**不设** `CONFIG_XNU_BUILD_ARCHIVES`，先跑一遍产出 compile records + 一个内核（脚本把它的 prelink 输出放到 builder 期望的 candidate 名下），再切回正式 defconfig 构建。
- **原文档完全没有这一条**，而它是"开工第一步"，否则一个 archive 都加不进去。

### B2 显示有两个 C 入口，不是一个
- `native_legacy_display_probe()`：early 入口，由 **`UniXNU/patches/xnu/offline-component-load-probes.patch:79-80`** 从 `bsd_init` 调用。
- `native_legacy_display_late_probe()`：late 入口，由 **`offline-legacy-start.patch:8-14`** 在 `bsd_autoconf()` 末尾 `IOKitBSDInit()` 之后调用（`#if (DEVELOPMENT || DEBUG) && XNU_NATIVE_LEGACY_DISPLAY`）。
- 两者都由 **arch 层** series 自动带入 dagu：`profiles/arch/arm64/patches/xnu/series:34-35`（dagu 的 `patch_series` 第一层就是 `arch:patches/xnu/series`）。⇒ 板级 probe **必须同时导出这两个符号**，缺一个就是链接期 `extern` 未定义或永不点屏。
- sheng 的实现形态（`/tmp/sheng-LegacyDisplayProbe.cpp:493-545`）：early 入口做 `OSMetaClass::preModLoad(g_kernel_kmod_info.name)` → `native_legacy_display_static_init()`（即被 objcopy 移出 `__mod_init_func`、再 globalize 的 `__GLOBAL__sub_I_NativeLegacyDisplay.cpp`）→ `postModLoad` → `PE_current_console` 几何校验 → `native_legacy_display_allocate()` → `init()`，`offline-legacy-phase=2/3/4` 时**保留对象到 `bsd_autoconf`**（IOSurface 要等 IOBSD 资源发布）。

### B3 late 归档的 ABI 校验命令（原文档只说"会校验"）
```bash
# 1) ABI 审计：读 candidate，产出槽位/方法表
python3 scripts/audit-mobile-graphics-legacy.py
#    → build/display-analysis/mobile-graphics-legacy-abi.json
# 2) 构建期强制校验（无需手动）：内核链接脚本读同目录 build-report.json
#    archive_sha256 必须等于产物 sha256；source_sha256 必须等于各源文件当前 sha256
#    否则 "Rebuild and qualify the exact owned Legacy archive before linking"
```
对应源码 `scripts/build-xnu-4k-baseline.sh:683-694`（LEGACY）/ `:668-673`（MOBILE）。**改任何源文件后不重跑 builder = 硬失败**，这是最容易被误判成"链接器坏了"的坑。

### B4 工具链硬依赖（macOS 侧，缺一不可）
- `xcrun --sdk iphoneos --show-sdk-path`、`xcrun clang -target <TRIPLE>`、`xcrun ar`
- `brew --prefix llvm` 下的 `llvm-objcopy`（`--remove-section=__DATA,__mod_init_func --globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp`）
- 复刻 XNU 编译命令用的记录文件：`build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json`、`…/osfmk/DEVELOPMENT/startup.o.json`（dagu 侧 ✅ 已存在）
- `build/.cache/xnu-work/osfmk`（头文件）；`scripts/build-arm-driver.py`（dagu 已有同名覆盖版，190 槽 ABI 相关，勿再改）

### B5 背光常量（原文档数值正确，这里补行号与"必须搬的文件"）
`UniXNU-sheng/package/AppleARMBacklight.cpp`（本机 `/tmp/dl-AppleARMBacklight.cpp`，555 行）：
- `:50` `kGcc=0x100000, kSeA=0xa84000, kSeB=0x988000` → dagu 改 `kSeA=0xa8c000, kSeB=0xa84000`
- `:56` `kAddress=0x11, kBrtLsb=0x04, kBrtMsb=0x05`；`:60` `kMaxLevel=2047, kStepMs=16, kPollMs=1, kStepDeadlineMs=25`
- `:45` `extern "C" int armcpu_spi_attach(uint32_t,bool,void(*)(void*),void*,uint32_t*,uint64_t*)`（weak_import，由 `ArmCpu.cpp` 提供；dagu 已选 `ArmCpu`）
- **必须一起搬进 `UniXNU-dagu/package/`**：`AppleARMBacklight.cpp` + `GeniI2c.{c,h}` + `BacklightProbe.cpp`（后者仅 24 行，纯转发）。`geni_i2c_*` 在 UniXNU catalog 里**不存在**（`components.toml` 只有 `QcomGeniSpi`），这是硬缺口。

### B6 触摸的接缝是 7 个全局变量（不是 API）
`NativeHidInput.cpp:28,33-34`：
```c
extern "C" void native_touch_set_sink(void (*)(void*), void*);
extern volatile uint32_t native_touch_seq, native_touch_count, native_touch_hid_reports;
extern volatile int native_touch_xs[12], native_touch_ys[12], native_touch_ids[12];
```
消费者在 `:286-293` 用 seq 前后比对判撕裂（`:293` 不等就重试），`:465` 在 `start()` 里 `native_touch_set_sink(&NativeHidInput::touchNotify,this)`。
⇒ dagu 的 Himax 生产者只需：填 7 个全局（归一化 0..32767）+ 抬手指补 tip-up → 调 sink；**HID 侧零改动**。

### B7 `[kernel.embedded_components]` 是**真键**，原文档的三条硬错误需逐条确认（已确认）
`scripts/unixnu/kernel.py:119-129`：
1. 组件必须已被 `[components] include`（`:124`）；
2. 映射的命令必须是普通字符串、不能以 `component:` 开头、且在 `archives` 里**恰好出现一次**（`:126`）；
3. 同一组件 ID 不得再以 `component:<ID>` 出现在 archives（`:128`，"also has a standalone recipe"）。
`PLAN` §3 对此的描述完全正确，可直接按它写 `board.toml`。

### B8 `[kernel] archives` 是整体替换（原文档提到，给个数）
dagu 现有 **14** 条（`UniXNU-dagu/board.toml:18-49`）。追加显示脚本时必须整套重列，且顺序决定先后（archives 在 link 前依次执行）。

---

## C. 本次新确认的事实（路径 + 行号）

| # | 事实 | 证据 |
|---|---|---|
| C1 | GopFramebuffer 组件元数据：`build=[]`、`build_stage="embedded"`、`legacy_outputs` 把旧名映射到 `build/gop-framebuffer/libGopFramebuffer.late.a` | `UniXNU/components.toml:207-227` |
| C2 | legacy 归档路径/强载/报告校验 | `UniXNU/scripts/build-xnu-4k-baseline.sh:683-694`；MOBILE 路径 `:668-673` |
| C3 | `CONFIG_XNU_NATIVE_LEGACY_DISPLAY` → `XNU_NATIVE_LEGACY_DISPLAY` 注入 `bsd_init.o` 与 `IOUserClient.cpo`，并有 stamp 强制重编 | `build-xnu-4k-baseline.sh:371,377-391,382` |
| C4 | dagu 目前就是 **DEVELOPMENT** 构建（`#if (DEVELOPMENT\|\|DEBUG)` 成立，无需改 flavor） | `out/dagu/ipados-17.7.11-21H461/dagu/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/` 存在 |
| C5 | `PE_current_console()` **原样**返回 `PE_state.video`（含 boot-args 的**物理** `v_baseAddr`） | `osfmk/pexpert/arm/pe_init.c:544-549`（dagu tree `.cache/xnu-work`） |
| C6 | `initialize_screen()` 映射后只改自己的静态 `vinfo`：`v_physaddr=boot&~3`、`v_baseaddr=ml_io_map_unmappable(...VM_WIMG_WCOMB)`，不回写 `PE_state.video` | `osfmk/console/video_console.c:2843-2891`（含 dagu 补丁后的 `makeMapping = TRUE`） |
| C7 | 显示 driver 读 `PE_current_console` 并**自行**用 IOMemoryDescriptor 建 `bootMapping`，再断言 physical/length | `drivers/GopFramebuffer/NativeLegacyDisplay.cpp:329,623-625,654-656,996-1009` |
| C8 | sheng 的构建配方全貌（349 行）：audit → 生成 358 槽 `OriginalLegacyFramebufferABI.h`（`static_assert(sizeof==0x18a0)`）→ `build-arm-driver.py NativeLegacyDisplay` → vtable 重定位表校验（owned = `0,1,7,14,84,86,87,141,155,184,188,288,290,296,301`）→ 绑定 15 个原始地址 → `ar` 到 `build/native-legacy-display/libNativeLegacyDisplay.late.a` → 写 `build-report.json` | MAC `/tmp/sheng-gop.py:1-120,120-200` |
| C9 | 审计脚本的 candidate 回退与 family 哈希 | `UniXNU/scripts/audit-mobile-graphics-legacy.py:13-19,14` |
| C10 | HID builder 的 candidate 回退与 IOHIDFamily 哈希；207 槽 vptr | `UniXNU/scripts/build-sheng-hid-input.py:22-30,33` |
| C11 | dagu `.config` 现状：**无任何 DISPLAY 项**；`CONFIG_XNU_BUILD_ARCHIVES=y`；`CONFIG_XNU_NATIVE_ADRENO` 未开 | `out/dagu/ipados-17.7.11-21H461/dagu/.config:1,12,30` |
| C12 | `offline-component-load-probes.patch` / `offline-legacy-start.patch` 都在 **arch 层** series（dagu 自动应用） | `profiles/arch/arm64/patches/xnu/series:34-35` |
| C13 | dagu `kits/dagu -> UniXNU-dagu/package`、`kits/XnuPrelink -> UniXNU/kits/XnuPrelink` 符号链接已就位 | `out/dagu/ipados-17.7.11-21H461/dagu/tree/kits/` |
| C14 | GOP 内存窗口已在固件内存图里登记为保留区 `Display Reserved 0x9C000000 + 0x2400000` | `uefi-dagu/Platforms/Xiaomi/daguPkg/Library/MemoryMapLib/MemoryMapLib.c:17` |
| C15 | 面板/背光/触摸的硬件值（1600×2560、KTZ8866×2@0x11、Himax SPI 4 MHz/IRQ39/RST100、coords 1600×2560）与原文档一致，无需修正 | `UniXNU/docs/.vitepress/device-records/dagu.toml` display/input 两节 |

---

## D. 可直接执行的下一步（按依赖排序，1→4 是唯一正确顺序）

1. **打通 bootstrap**：新增 `UniXNU-dagu/configs/dagu_bootstrap_defconfig`（照 `alioth_bootstrap_defconfig` 形态，不设 `CONFIG_XNU_BUILD_ARCHIVES`）→ `unixnu defconfig dagu_bootstrap_defconfig` → `unixnu build kernel` → 确认 `tree/build/xnu-prelink/*candidate.macho`（含 `.json`）产出；把该产物落到显示 builder 期望的名字（`native-owner-mobile-graphics-candidate.macho`）。**不做这步，后面所有改动都无法构建。**
2. **跑一次 ABI 审计**：`python3 scripts/audit-mobile-graphics-legacy.py`，把 `build/display-analysis/mobile-graphics-legacy-abi.json` 与 sheng 的槽位/`pure`/owned 集合对比；`FAMILY_TEXT_SHA` 必须匹配（同 profile 应一致）。这一步回答"dagu 的 kernelcache 是否真的与 sheng 同 ABI"。
3. **写板级最小 probe**：`UniXNU-dagu/package/LegacyDisplayProbe.cpp`，只做 early+late 两个入口 + `preModLoad/static_init/postModLoad` + `PE_current_console` 几何校验 + `native_legacy_display_allocate()/init()` + `offline-legacy-phase=4` + 一块 4 KiB 计数器（先不要抄 sheng 的 700 行诊断面）。配套 `UniXNU-dagu/scripts/build-gop-legacy-display-dagu.py`（裁剪版：只保留 audit → ABI 头 → `build-arm-driver.py NativeLegacyDisplay` → probe 编译 → ar → `build-report.json`）。
4. **打开服务**：`board.toml` 加 `"GopFramebuffer"` 到 `[components] include`（整体重列现有 8 项）、`[kernel.embedded_components] GopFramebuffer = "build-gop-legacy-display-dagu.py"`、archives 里**恰好一条**同名命令（整体重列 14 条）；defconfig 加 `CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`；kernel_args 先只加 `offline-legacy-pm=1 offline-legacy-phase=4`（逐步加 `-register`/`-gop`/`-transfer`/`-validate`）。

---

## E. 仍不确定（原文档一致，按优先级）

1. **面板是否仍在 DPU 自动刷新**：若当前 kprintf 文字真的在屏上滚动，则最小里程碑（CPU 拷贝写入 `0x9C000000`）**完全不需要碰 MDP/DSI**，工作量砍掉一半；若屏是静态的，则必须先解决 DPU 扫描/自刷新。**这不是文档问题，是需要一次实机观察的判据**，应作为 D1 的第一个实验。
2. DarwinBoot 的 `mapDeviceMemoryWithIndex(0)` 是否覆盖 `0x9C000000`、长度是否恰为 `6400*2560`（A3 已把"映射不可能"排除，剩这一条）。
3. Himax 具体型号 / 是否需主机下发固件 / 报告 body 布局（`hx83112b` 还是 `hx83121`；FDT 只有 `himax,hxcommon`），以及 `touch_vddio_vreg`（GPIO 69）在 dagu 由谁打开。

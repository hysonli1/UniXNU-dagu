# dagu 显示与背光接入调研

> 目标：把 dagu 从「GOP 帧缓冲只做 kprintf 控制台」推进到「显示服务发布 + 背光点亮」。只读取证：Mac 工作区 `/Users/mymac/Desktop/work/unixnu-dagu-3/`。
> 已确认前提：面板 1600×2560；GOP 物理 `0x9C000000`、stride 6400B、32bpp；内核目前仅靠 `dagu-video-physical.patch` 映射它做 kprintf。

## 1. GopFramebuffer 的接触面

| 文件 | 职责 |
|---|---|
| `NativeLegacyDisplay.cpp`（1230 行） | iPadOS 17 路线的 OS 显示接口。`class NativeLegacyDisplay : IOMobileFramebufferLegacy`（`:190`，metaclass `:1227`）；`start()`（`:509`）→`startDisplay()`（`:523`）→基类 `start(provider)`（`:524`）；`publishOneLayer()` 只发布 `IOMFBNumLayers{MaxNumLayers=1}`（`:517-521`）；`registerService()` 仅在 `vsync`>60Hz 时补发 `IOMFBDisplayRefresh`（`:563-566`）；PM 是 `offline-legacy-pm`/`-phase` 自造的 `registerPowerDriver`（`:531-548`）。导出 C 入口 `native_legacy_display_allocate`（`:1229`）、`native_legacy_direct_snapshot`/`native_legacy_gpu_complete`（`:1228`/`:1230`） |
| `NativeGOPPresenter.cpp`（362 行） | 帧所有权与交接，**不是合成器**。`NativeGOPPresenter : IOService`（`:33`）+ `NativeGOPClient : IOUserClient`（`:74`）；C 入口 `native_gop_presenter_create`（`:94`）、`…_set_source`（`:252`）、`native_gop_gpu_offer`（`:255`）。`transfer()`（`:121`）CPU 拷贝、`waitSwap()`（`:156`）按 `NGPSwap` 映射帧页、`completeSwap()`（`:220`）退休；`externalMethod`（`:347`）逐项校验结构尺寸防 ABI 漂移 |
| `NativeGOPWire.h`（19 行） | 唯一线上 ABI。自述 *"Actual firmware scanout transfer, not a compositor or hardware vblank ABI"*；格式 `NGP_BGRX8888=1 / RGBA16F_LINEAR=2 / ENCODED=3`，方法号 `0..3`，`static_assert` 锁死尺寸（Wait=8/Swap=48/Complete=16/Mode=40/Present=32/Transfer=16） |
| `NativeMobileDisplay.cpp`（140 行） | iPadOS 24A446/27 的 190 槽骨架：`IOMobileFramebuffer` 子类，只实现 `getDisplayDimensions`（`:21`）与 `releaseClientState`（`:51`），其余槽 `unclassifiedNNN()`→`panic`（`:27-121`）；工厂要求父 metaclass 先注册（`:130-140`）。不发布、不点屏 |

- **四个触点**：①provider 方法——显示栈靠「190 槽全占满」认驱动（缺一即 panic，`OriginalMobileFramebufferABI.h`）；②`create_default_fb_surface()`——家族的 **void 返回槽**，由原版 `start` 调用，适配器先用原始 IOSurfaceRoot 工厂建 BGRA IOSurface 再交引用，残留值是返回寄存器而非对象指针（`UniXNU/docs/porting/display.md:73`）；**GopFramebuffer 内无此实现**；③`NGPPresent/NGPSwap/NGPComplete`——present 入帧→swap 映射→complete 退休，超时按同 sequence 走错误路径；④IOSurface——只认 `metaCast("IOSurface")`（`:644`/`:916`）且只扫 1 层：不发布 `IOMFBNumLayers` 时 CoreAnimation 会把应用的整屏 Metal 层当独立层交给不存在的 IOSurfaceAccelerator 缩放，backboardd 直接 abort（`:514-521`）。
- **`late.a` 为什么 late**：device 的 `build-gop-legacy-display*.py` 要拿 prelinked candidate 做 190 槽 ABI 校验后才产出 late 归档（`docs/porting/display.md:42-44`）；该归档在链接时被 **`-Wl,-force_load`** 整包塞进内核（`scripts/build-xnu-4k-baseline.sh:668-670,694`），因为里面的 C++ 构造/注册在普通 `-l` 下会被丢掉；链接前脚本还要求同名 `build-report.json` 的 `archive_sha256`/`source_sha256` 与实际产物逐项相符，否则硬失败 "Rebuild and qualify…"（`:670-680,684-693`）。

## 2. 接入 dagu 需要什么

- **`[components] include`**：加 `"GopFramebuffer"`；该数组**整体替换**继承值，必须把现存 8 项全部重列（`board.toml:13`；`UniXNU/docs/reference/components.md:48-49,62-63`）。
- **只写 `component:GopFramebuffer` 是不够的**：`archive_plan()` 只把「`build` 非空且 `build_stage=="kernel"`」的组件展开成 recipe（`scripts/unixnu/kernel.py:117-119,157-161`），而 GopFramebuffer 是 `build=[]` + `build_stage="embedded"`（`components.toml:224-225`）——`component:` 只被标 visited，**不产出归档，也不报错**（静默空转，最危险）。
- **正确姿势**：`[kernel.embedded_components]` 里写 `GopFramebuffer = "build-gop-legacy-display-dagu.py"`，并让同一命令在 `[kernel] archives` 中**恰好出现一次**；同 ID 再出现 `component:` 会硬报错 `also has a standalone recipe`（`kernel.py:122-129`；机制见 `docs/reference/components.md:53-60`）。`archives` 整体替换，device 列表须重复全部 arch 条目（`board.toml:18-20`）。
- **defconfig**：`CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`（`docs/porting/display.md:47`）。机制是 `CONFIG_XNU_*` → 构建脚本的 `XNU_*` 变量（`scripts/unixnu/kernel.py:18`），最终以 `-DXNU_NATIVE_LEGACY_DISPLAY=` 注入 `bsd_init.o`（`build-xnu-4k-baseline.sh:371`）和 `IOUserClient.cpo`（`:382`），并靠 stamp 删旧对象强制重编（`:377-385`）。另一条路 `CONFIG_XNU_NATIVE_MOBILE_DISPLAY` 只要 iPadOS 27 API；dagu 目标 `ipados-17.7.11-21H461`，走 LEGACY。
- **归档路径是硬约定**：`XNU_NATIVE_LEGACY_DISPLAY=1` 时脚本只认 `build/native-legacy-display/libNativeLegacyDisplay.late.a`（`:683`），MOBILE 认 `build/gop-framebuffer/libGopFramebuffer.late.a`（`:668`）。dagu 版脚本必须把产物装到前者并同时写 `build-report.json`。
- **flavor 已满足**：arch 层 `patches/xnu/offline-legacy-start.patch` 把调用包在 `#if (DEVELOPMENT || DEBUG) && defined(XNU_NATIVE_LEGACY_DISPLAY)` 内，在 `bsd_autoconf()` 末尾 `IOKitBSDInit()` 之后调 `native_legacy_display_late_probe()`（`:8-14`）；而内核按 `DEVELOPMENT_ARM64_BCM2837` 构建（`build-xnu-4k-baseline.sh:104,185`），`DEVELOPMENT` 成立，不必改 flavor。
- **kernel_args**（`board.toml:128` 现有项保留）：`vsync=120`（`vsync=<Hz>`，0/缺省=关，`NativeLegacyDisplay.cpp:106`；<60 不补发 refresh）；`offline-legacy-pm=1` + `offline-legacy-phase=4`（`:531-534`）；`offline-legacy-register=1`（`:561`）；`offline-legacy-gop=1`（`:993`）；`offline-legacy-transfer=1`（`:603`）；`offline-legacy-validate=1`（`:912`）；`offline-legacy-retire`/`-cpu-present`（`:795-796`）——**逐阶段开，不要一次全上**；`backlight=1`、`log-display=1`（`docs/porting/display.md:190-196`）。

## 3. 背光：KTZ8866 双控制器

sheng 参考 `UniXNU-sheng/package/AppleARMBacklight.cpp`（锚定 commit `516a7804`）：`kGcc=0x100000`、`kSeA=0xa84000`、`kSeB=0x988000`、`kAddress=0x11`、`kBrtLsb=0x04`/`kBrtMsb=0x05`、`kMaxLevel=2047`（11 bit）、`kStepMs=16`、`kPollMs=1`、`kStepDeadlineMs=25`、`kAttachTries=240`（`:41,47-48`）。引擎跑 bootloader 留下的 GENI I2C 固件，代码只把时钟重新投票拉起来；两个引擎同写 11 bit 亮度到 `0x04`(bits 2:0)+`0x05`；中断 SPI 354(a)/466(b) 走 `armcpu_spi_attach`（`:3-7,38`）。

dagu stock FDT 实测（`inputs/stock.fdt` 解析）：
- `ktz8866a` = `/soc/i2c@a8c000/ktz8866@11`，`ktz8866b` = `/soc/i2c@a84000/ktz8866@11`；两者 `compatible="ktz,ktz8866a|b"`、`reg=0x11`、`status=ok`、`ktz8866,hwen-gpio=<0x65 0x8b 0x00>`（GPIO 139）。
- `pm8150l-spmi-wled`（`/soc/qcom,spmi@c440000/qcom,pm8150l@5/qcom,wled@d800`）`status="disabled"`、`label="backlight"` ⇒ **面板背光由 KTZ8866 驱动，WLED 不参与**（WLED 只留 flash/torch 子节点）。
- ⇒ 与 sheng 的差异只有 **`kSeA`/`kSeB` 要对调**：dagu 的 a 是 `0xa8c000`、b 是 `0xa84000`；`kAddress=0x11`、亮度编码、`kMaxLevel=2047`、寄存器 `0x04/0x05` 全部可原样复用。
- **还缺件**：`GeniI2c.h` 及其 `geni_i2c_prepare/start/event/timeout` 不在 UniXNU（catalog 只有 `QcomGeniSpi`，`components.toml:187-205`），要连背光服务一起从 sheng 搬到 dagu 板级；`armcpu_spi_attach` 由 `ArmCpu.cpp:1319` 提供，dagu 已选 `ArmCpu`。
- iPadOS 17 只需发布 `backlight-control=true` + `IODisplayParameters.brightness{min,max,value}`；`BrightnessMilliNits`/`backlight-marketing-table` 只 iPadOS 27 需要（`docs/porting/display.md:150-175`）。`native_backlight_stats` 的 `[3]/[4]` 就是两引擎开机读回的档位，`[5]` 是传输错误数。

## 4. DTS 与帧缓冲

- 驱动**不匹配 DT 节点**（无 `IONameMatch`）；几何全部来自 `PE_current_console`（`:329`/`:996`）。
- 硬要求是 provider 的映射：`provider->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache)` 必须返回 `physicalAddress==video.v_baseAddr` 且 `length==rowBytes*height`，否则 `startHardware()` 直接 false（`:999-1002`）。dagu 现在只有 `dagu-video-physical.patch` 给 kprintf 做的映射，DarwinBoot provider 是否给出同区**待定**。
- 唯一真实 DT 读取：`/chosen/unique-chip-id`（`:1111`）参与 display container UUID；缺失则退化为只用 label（`:1107-1113`），不是硬依赖。`dot-pitch` 属性缺失只让 `getPixelInformation` 返回 `kIOReturnNotFound`（`:974-975`）。
- 发布面受编译开关控制：`DisplayAttributes/Transport/ColorElements/TimingElements/IOMFBMaxSrcPixels/IOMFBScalingLimits` 在 `-DNATIVE_LEGACY_MACOS` 下才发（`:1015,1092-1093`），默认面另有 `-DNATIVE_LEGACY_DEFAULT_SURFACE`（`:1011`）——dagu 版脚本要显式定这两个宏，**建议照 iPadOS 目标只开 DEFAULT_SURFACE**（推断，未验证）。
- `dts/dagu.dts`：**先不加任何显示节点**。项目规则是 UFS 节点一加就冻死（`AGENTS.md §1.2`），显示同理；几何走板级常量/钩子，等 ① 能出服务再考虑 `/chosen` 级属性。EFIDisplay 定在哪个通道也无需 DTS——GOP 已由固件启用。

## 5. 三步验证判据

| 步 | 通过判据 | 失败怎么读 |
|---|---|---|
| ① 服务发布 | 内核日志出现 late-probe/`NativeLegacyDisplay` 行，`IOMobileFramebuffer` 服务可见；backboardd 不再报 `Failed to create IOSurfaceAccelerator` | 链不上=late 归档 hash/`build-report.json` 校验失败（脚本会直接 exit）；pad 到 `unclassifiedNNN` panic=190 槽没占满 |
| ② 一帧上屏 | `transfer()` 路径把一帧写进 `0x9C000000`，屏上出现测试图；`native_gop` present/complete 计数增长 | 黑屏但计数增长=物理地址/stride 或缓存属性错；计数不动=presenter 没收到帧（`native_gop_gpu_offers`） |
| ③ 背光 | 日志 `[UniXNU backlight] physical brightness control selected`；`L` 行 `st=4`、`xerr=0`；min/mid/max 三档读回值与面板可见亮度同步 | 无变化=挂错控制器（先确认 WLED 仍 disabled）；读回不变=`native_backlight_stats[5]` 涨=GENI 传输失败；`[3]/[4]` 不等=只挂上一个引擎 |

## 6. 未知项

1. `0x9C000000` 属 bank0（非 owned DRAM），XNU 能否映射该物理区未验证——与 GPU 的 ZAP/cmd-db 是同一问题，可能必须先让 firmware 把 framebuffer 挪到 owned 区。
2. DarwinBoot provider 的 `mapDeviceMemoryWithIndex(0)` 是否覆盖该区、长度是否恰为 `6400*2560`，未实测。
3. `hwen-gpio` 的 phandle `0x65` 指向哪个 GPIO 控制器、pinctrl 默认态与上电时序未知（`0x8b`=139 引脚）。
4. `GeniI2c.h` 与 sheng 的 `build-gop-legacy-display.py` 不在本机，需从 github 取（唯一外部依赖）。
5. 无 DPU/DSI 驱动时 `vsync=` 只能是定时器近似，面板真实刷新率（60 还是 120）与 tearing 行为未知。

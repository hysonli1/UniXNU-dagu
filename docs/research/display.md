# dagu 显示与背光接入调研

> 状态：**v1 完成**（2026-11-18）。范围：把 dagu 从"只映射 GOP 帧缓冲做 kprintf 控制台"推进到"有显示机构建 + 背光可点亮"。
> 取证：Mac 只读工作区 `/Users/mymac/Desktop/work/unixnu-dagu-3/`、`unixnu.com/porting/display`、`UniXNU/drivers/GopFramebuffer/`、`inputs/stock.fdt`。

## 0. 既有事实

- 面板 1600×2560；UEFI GOP 帧缓冲物理 `0x9C000000`、stride 6400B、32bpp（内核日志 `initialize_screen: b=9C000000, w=0x640, h=0xA00, r=0x1900`）。
- 内核目前仅用 `patches/xnu/dagu-video-physical.patch` 把该帧缓冲映射为 kprintf 控制台。
- 背光：**KTZ8866 ×2 @ I2C `0x11`**（stock FDT `ktz8866@11`、`Pktz,ktz8866a`/`b`、`ktz8866,hwen-gpio`），另有 **PM8150L SPMI WLED**（`qcom,pm8150l-spmi-wled`、`qcom,wled@d800`）。sheng 的 `AppleARMBacklight.cpp` 正是 KTZ8866 双控制器实现。
- `GopFramebuffer` 在 `components.toml` 的 `os_abi` 含 `ipados-17.7.11-21H461`，`build_stage = "embedded"`，**`build = []`**（没有构建脚本条目），`outputs = libGopFramebuffer.a` + `libGopFramebuffer.late.a`。

## 1. GopFramebuffer 的接触面

出处：`UniXNU/drivers/GopFramebuffer/`（`NativeLegacyDisplay.cpp` 1230 行、`NativeGOPPresenter.cpp` 362 行、`NativeGOPWire.h` 19 行、`NativeMobileDisplay.cpp`、`OriginalMobileFramebufferABI.h`、`NativeLegacyRequest.h`）。

| 文件 | 职责 |
|---|---|
| `NativeLegacyDisplay.cpp` | `class NativeLegacyDisplay : IOMobileFramebufferLegacy`（`:1227`）。`start()`（`:509`）自检 → `IOMobileFramebufferLegacy::start(provider)`（`:524`）；`setPowerState()`（`:551`）。只接受真 `IOSurface`（`metaCast("IOSurface")`，`:644`/`:916`）且只接受单层（`:515-516` 注释：2/3/4 层要走 IOSurfaceAccelerator scaler，本机没有 → backboardd 报 `Failed to create IOSurfaceAccelerator`）。GPU 路径经 `native_legacy_gpu_offer(...)`（`:697`）。对板级暴露 `native_legacy_*` 弱符号钩子（`:28-48`）。导出 `native_legacy_direct_snapshot` / `native_legacy_display_allocate` / `native_legacy_gpu_complete`（`:1228-1230`） |
| `NativeGOPPresenter.cpp` | `NativeGOPPresenter : IOService` + `NativeGOPClient : IOUserClient`（`:92-93`）。`native_gop_presenter_create()`（`:94`）、`set_source()`（`:252`）、`gpu_offer()`（`:255`）。`offer()`（`:144`）收帧（descriptor+stride+w/h+format）；`waitSwap()`（`:156`）按 `NGPSwap` 等帧；`transfer()`（`:121`）CPU 拷贝；`completeSwap()`（`:220`）回收；`handoffCall()`（`:262`）分派 `NGP_METHOD_MODE/PRESENT/WAIT_SWAP/COMPLETE_SWAP`；`handoffMemory()`（`:284`）给 `NGP_MEMORY_SCANOUT_RW`。**这里不点像素**，只做所有权与序列号记账 |
| `NativeGOPWire.h` | 唯一线上 ABI。头注释：*"Actual firmware scanout transfer, not a compositor or hardware vblank ABI"*。格式 `NGP_BGRX8888=1 / NGP_RGBA16F_LINEAR=2 / NGP_RGBA16F_ENCODED=3`，方法 `0..3`，`NGPMode/NGPPresent/NGPTransfer/NGPWait/NGPSwap/NGPComplete` 全有 `static_assert` 尺寸锁（`NGPWait=8`、`NGPSwap=48`、`NGPComplete=16`、`NGPMode=40`、`NGPPresent=32`、`NGPTransfer=16`） |

**与 iOS 显示栈的四个接触点**

| 触点 | 位置 | 语义 |
|---|---|---|
| provider 方法 | `NativeLegacyDisplay` override `start`/`setPowerState` | 190 槽 ABI（`OriginalMobileFramebufferABI.h`）；未实现的槽是 `unclassifiedNNN()` → `panic`（`NativeMobileDisplay.cpp:35-121`）⇒ **必须槽位全占满**，不能部分实现 |
| `create_default_fb_surface()` | 显示家族的 **void 返回槽** | 适配器先用原版 IOSurfaceRoot 工厂建 BGRA IOSurface、校验 allocation/geometry，再把引用交给家族 default-surface 字段；**返回值是残留寄存器，不是对象指针**（`docs/porting/display.md:94-97`） |
| `NGPPresent/NGPSwap/NGPComplete` | `NativeGOPWire.h` + selector 0..3 | present 入帧 → swap 等帧并映射 → complete 回收；超时同 sequence 走错误路径 |
| IOSurface | `NativeLegacyDisplay.cpp:644/916` | 一次 swap 一个全屏 surface；8-bit BGRA / 单平面压缩 / half-float RGBA |

**为什么是 late archive**：`libGopFramebuffer.late.a` 的静态初始化器被移出 `__mod_init_func`，等原版 `IOMobileGraphicsFamily`/`IOMobileFramebuffer` 类加载后才由板级钩子注册 —— 与我们对 `NativeUfs`/`NativeRamBlock` 用过的手法一致（`patches/shengufs-dagu.patch` 里 `__GLOBAL__sub_I_*` + `preModLoad/postModLoad`）。

## 2. 构建脚本：现成的 audit 工具链，缺一个 dagu 版 driver 脚本

`UniXNU/scripts/` 已有一整套显示相关校验器（都不需要新写）：

| 脚本 | 用途 |
|---|---|
| `audit-mobile-graphics-legacy.py` / `audit-target-display-query.py` | 对候选内核做 190 槽 ABI 审计 |
| `check-native-legacy-display.py` / `check-mobile-display-provider.py` | 类/服务形态检查 |
| `check-offline-legacy-swap.py` / `check-gop-handoff-checkpoints.py` | swap 与交接检查 |
| `check-original-display-mode.py` / `check-original-display-exception-checkpoints.py` / `check-native-legacy-logical-pm.py` / `check-display-client.py` | 模式/异常/电源/客户端检查 |

`docs/porting/display.md:41` 对 sheng 的做法描述：**用 `scripts/build-gop-legacy-display.py` 对 prelinked candidate 做 ABI 方法资格校验，再产出 late display archive**；它同时构建背光服务并注册（`display.md:129` 用 `rg -n 'backlight|GeniI2c' scripts/build-gop-legacy-display.py` 定位）。

⇒ **dagu 侧要做的是**：照 sheng 的 `build-gop-legacy-display.py` 写 `UniXNU-dagu/scripts/build-gop-legacy-display-dagu.py`，把三处输入换成 dagu 的：
1. **候选内核**：`out/dagu/ipados-17.7.11-21H461/dagu/kernel/kernel.macho`（每次内核重建都要重跑 audit，槽位地址会变）；
2. **GOP 几何**：`0x9C000000` / 1600×2560 / stride 6400 / BGRA8888（来自 DarwinBoot 交接，不用硬编码在驱动里）；
3. **背光**：KTZ8866 双控制器 @ `0x11` + `hwen-gpio`，替换 sheng 的板级常量。

sheng 的该脚本不在本仓库（`refs/` 只有 `UniXNU-sm8250-common`），需从 github.com/UniXNU/UniXNU-sheng 取一份作参照 —— **这是本节唯一的外部件依赖**。

## 3. 板级配置改动清单

| 文件 | 改动 | 依据 |
|---|---|---|
| `UniXNU-dagu/board.toml` `[components] include` | 加 `"GopFramebuffer"` | 组件选择（`components.toml:208-227`） |
| `board.toml` `[kernel] archives` | 加 `"build-gop-legacy-display-dagu.py"`（裸文件名 → `tree/scripts/`） | AGENTS.md §1.1 的 archives 解析规则 |
| `configs/dagu_defconfig` | `CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`；若要新 mobile display 变体再开 `CONFIG_XNU_NATIVE_MOBILE_DISPLAY` | `kernel.py:18` 注释："CONFIG_XNU_* of the defconfig become XNU_* variables"；`build-xnu-4k-baseline.sh:377,382` 消费 `XNU_NATIVE_LEGACY_DISPLAY` / `XNU_NATIVE_MOBILE_DISPLAY`，并带 stamp 触发 IOUserClient.cpo 重编 |
| `board.toml` `[payload] kernel_args` | 加 `vsync=<Hz>`（先 60 或 120 试）；`backlight=1`；`log-display=1`（调试期） | `docs/porting/display.md` §2/§3；`AppleARMBacklight` 的 boot args 表 |
| `dts/dagu.dts` | **先不加节点**：GOP 几何走驱动常量/板级钩子；等驱动能跑再考虑加 `display` 节点 | 项目规则：UFS 加 `interrupts` 就冻死（`dts/dagu.dts` 注释），显示同理要谨慎 |
| `patches/xnu/series` | 不需要补丁；`dagu-video-physical.patch` 保留（kprintf 控制台仍靠它） | — |

## 4. 背光：KTZ8866（与 sheng 同款，改常量即可）

参考实现 `UniXNU-sheng/package/AppleARMBacklight.cpp`（KTZ8866 双控制器 + `GeniI2c.h`）。dagu 要替换的点：

| 项 | sheng 值（需按本机核对） | dagu 值 |
|---|---|---|
| 控制器数量 | 2 | **2**（`ktz8866a` / `ktz8866b`）✅ |
| I2C 从地址 | 0x11 | **0x11** ✅（`ktz8866@11`） |
| `hwen-gpio` | 板级 GPIO | `ktz8866,hwen-gpio`（FDT 有，具体 GPIO 号待解析） |
| I2C 引擎 | GENI I2C | dagu 有 `i2c@880000`…`i2c@a80000` 一组 GENI SE，**需确认背光挂在哪个 SE**（未知） |
| 亮度编码 / `kMaxLevel` | KTZ8866 寄存器映射 | 同款芯片，寄存器序列可复用；`kMaxLevel` 与 `kSeA/kSeB` 需按 FDT 核对 |
| published properties | `backlight-control`、`IODisplayParameters.brightness` | 同（iOS 17 用 brightness；`BrightnessMilliNits`/marketing-table 是 iPadOS 27 才需要） |

**注意**：FDT 里还有 PM8150L SPMI WLED（`qcom,pm8150l-spmi-wled`）。dagu 的面板很可能由 **WLED + KTZ8866 混合**驱动（WLED 做闪光灯/或做背光主控，KTZ8866 做面板背光）。要先确认"面板背光到底由谁驱动"，否则会点不亮 —— 这是**本线第一优先要确认的硬件问题**。

## 5. 三步验证判据

| 步 | 目标 | 通过判据 | 失败怎么读 |
|---|---|---|---|
| ① 服务发布 | `IOMobileFramebuffer` 服务出现、backboardd 能建 surface | 日志 `NativeLegacyDisplay` 相关行；`backboardd` 不再报 `Failed to create IOSurfaceAccelerator`；iOSurface 分配成功 | 服务不出现=late archive 没注册/槽位审计失败；`unclassifiedNNN` panic=ABI 槽没占满 |
| ② 一帧上屏 | CPU 拷贝路径（`transfer()`）把一帧写进 `0x9C000000` | 屏上出现该帧（例如纯色/测试图）；swap 完成计数增长 | 黑屏但计数增长=扫描内存地址/stride 错；计数不动=presenter 没收到帧 |
| ③ 背光 | min/mid/max 可读回、可见变化 | 系统日志 `[UniXNU backlight] physical brightness control selected`；`L` 行 `st=4`、`xerr=0`；滑条改变亮度 | 无变化=挂错控制器（KTZ8866 vs WLED）；读回不变=I2C 传输失败 |

## 6. 未知项

1. **面板背光主控是 KTZ8866 还是 PM8150L WLED**（决定背光驱动写哪个）。
2. 背光挂在哪条 GENI I2C SE 上（`i2c@880000`…`i2c@a80000` 共十几个）+ `hwen-gpio` 具体引脚。
3. `0x9C000000` 那块 splash 区在 **bank0**（我们不拥有 bank0）——XNU 能否映射非 owned DRAM 的物理页，**未验证**（与 GPU 的 ZAP/cmd-db 是同一个问题）。
4. sheng 的 `build-gop-legacy-display.py` 未在本机，需从 GitHub 取（唯一外部依赖）。
5. 没有 DPU/DSI 驱动时，`vsync=` 只能靠定时器近似；面板真实刷新率与 tearing 行为未知。

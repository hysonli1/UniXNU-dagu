# dagu 显示驱动移植：A–E 结论与取证

> 范围：把官方 `GopFramebuffer` 接到 dagu（SM8250-AC / Adreno 650，iPadOS 17.7.11-21H461）。
> 所有路径相对 Mac 工作区 `/Users/mymac/Desktop/work/unixnu-dagu-3/`。
> 对应脚本：`UniXNU-dagu/scripts/build-gop-display-dagu.py`（本次新增，可独立运行）。
> 本文只写**已验证**的结论；取不到证据的一律列入 §6「未确定」。

---

## A. dagu 需要哪个 archive

**结论：只需要一个，`build/native-legacy-display/libNativeLegacyDisplay.late.a`。**

| 现象 | 证据 |
|---|---|
| 内核只 force_load 一个显示归档，路径由配置二选一 | `UniXNU/scripts/build-xnu-4k-baseline.sh:667-680`（MOBILE → `build/gop-framebuffer/libGopFramebuffer.late.a`）、`:681-696`（LEGACY → `build/native-legacy-display/libNativeLegacyDisplay.late.a`） |
| 链接前校验归档哈希 + 每个 `source_sha256` | 同文件 `:684-693`（LEGACY 版还逐条重算源文件，不符即 `Rebuild the owned Legacy archive after changing …`） |
| `libGopFramebuffer.a`（不带 late）**没有任何消费方** | 全树 grep `libGopFramebuffer` 只命中 `build-xnu-4k-baseline.sh:668`（`.late.a`）；`components.toml:225` 的 `outputs` 仅是目录元信息（`UniXNU/docs/reference/components.md:39`），`components.py:160-180` 的 `sync_outputs()` 只处理 `legacy_outputs`，不读 `outputs` |
| 参考板也没有产出 `.a` | `UniXNU-sheng/scripts/build-gop-framebuffer.py:94-95` 只 `ar rcs libGopFramebuffer.late.a`，成员是 `NativeMobileDisplay.late.o + original-bindings.o + MobileDisplayProviderProbe.o` |

**iPadOS 17 走 LEGACY 路线**：`CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y` 对应 `XNU_NATIVE_LEGACY_DISPLAY=1`
（`UniXNU/scripts/unixnu/kernel.py:17-25` 把 `CONFIG_XNU_*` 映射成 `XNU_*`，再由
`build-xnu-4k-baseline.sh:371,382` 注入 `bsd_init.o` 与 `IOUserClient.cpo` 的 `-D`）。

**`.a` 与 `.late.a` 的分工（据参考实现反推，非目录文档结论）**：
- `.late.a` 里的对象经过「删 `__DATA,__mod_init_func` + 把 `__GLOBAL__sub_I_*` 提为全局」
  （`UniXNU-sheng/scripts/build-gop-legacy-display.py:200-204`；MOBILE 版 `build-gop-framebuffer.py:72-74`），
  因此 C++ 类注册**不随内核模块初始化发生**，而由 late-probe 自己调用；
- 不带 late 的 `.a` 就是同一批对象保留初始化段，官方树里没有消费方，dagu 不需要。

dagu 脚本当前产出：`original-bindings.o` + `NativeLegacyDisplay.late.o`
（`--with-presenter` 时追加 `NativeGOPPresenter.late.o`，参考板把 presenter 放在同一归档：
`build-gop-legacy-display.py:327-341`）。

---

## B. `IOMobileFramebufferLegacy` C++ 符号怎么拿地址

### B1. 符号表路线的实测结果（全部为负）

| 命令（Mac，`export PATH="$HOME/llvm-env/bin:$PATH"`） | 结果 |
|---|---|
| `llvm-nm UniXNU-dagu/out/dagu/ipados-17.7.11-21H461/dagu/kernel/kernel.macho \| grep -i mobileframebuffer` | **0 行**（该镜像共 69798 个符号，`IOMobileFramebuffer` 一个都没有；`llvm-nm -u` 未定义符号 0） |
| `llvm-nm UniXNU-dagu/out/ipsw/21H461/kernelcache.decompressed \| grep -i mobileframebuffer` | **0 行**（原始 kernelcache 的 LC_SYMTAB 只有 6056 条导出） |
| `native_prelink.exports()` 作用于 `kernel.macho` | 23044 条导出，`IOMobileFramebuffer*` 命中 **0** |
| `native_prelink.exports()` 作用于 `kernelcache.decompressed` | 6056 条导出，命中 **0** |
| `grep IOMobileFramebuffer …/kernel/kernel.json` | **0**（prelink 记录只有 `extents`/`bindings`/`module_entrypoints`，没有符号名） |

失败原因不是命令用错，而是 Apple 不导出这个类。**因此参考板那种「硬编码 + 断言」的
`original-bindings.S` 对 dagu 必须重做取证**。

### B2. 可以验证的正面事实

1. **原始族确实在 dagu 的内核镜像里**：`kernel.json` 的 `components` 含
   `com.apple.iokit.IOMobileGraphicsFamily`，`extents` 给出四段：
   `__TEXT 0xfffffff0045f5780+0x9708`、`__TEXT_EXEC 0xfffffff00576c000+0x36f74`、
   `__DATA_CONST 0xfffffff005f33840+0x63c0`、`__DATA 0xfffffff006b2e6c0+0x1f2c8`；
   `__TEXT_EXEC` 与 kernelcache 同址（+slide `0x1000000`）逐字节 **100% 相同**。
2. **内容锚点在 dagu 自己的 candidate 上成立**（`build-gop-display-dagu.py --audit` 每次都验）：
   - 构造函数头 `ADRP x8,page / ADD x8,x8,#lo / ADD x8,x8,#16` @ `0xfffffff0057865cc+0x0c` → vtable `0xfffffff005f38570`
   - `C2 @0xfffffff0057865cc` 的 `BL @+0x30` → `0xfffffff00577b510`（Service 构造）
   - `D2 @0xfffffff005786618` 的 `BL @+0x18` → `0xfffffff00577b55c`（Service 析构）
   - vtable 358 项**全非空**，其后 24 字节全 0
   - 抽象槽 = `[211,213,245,246,306,307,337,338,345]`（与参考板 iOS 17 审计一致）
3. **运行期动态获取的机制本来就存在**：arch 层补丁
   `UniXNU/patches/xnu/offline-component-load-probes.patch:67-77` 用
   `OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily")`；
   `:147-165` 用 `OSMetaClass::getMetaClassWithName("IOMobileFramebufferLegacy")` 与
   `allocClassWithName("IOMobileFramebufferUserClient")`，并把对象/vptr/metaclass/classSize
   记进 `native_mobile_graphics_*` 全局（这些符号在 dagu 的 kernel.macho 里共 12 个，
   `llvm-nm` 可见）。开关是 `offline-mobile-graphics-load=1`、`offline-mobile-graphics-client=1`。

### B3. 本脚本实际取到的地址（已跑通，`--audit` 输出）

```
legacy vtable: 0xfffffff005f38570 (358 entries)
constructor chain: 0xfffffff0057865cc -> 0xfffffff00577b510
destructor chain: 0xfffffff005786618 -> 0xfffffff00577b55c
abstract slots: [211, 213, 245, 246, 306, 307, 337, 338, 345]
```

绑定表（`build-report.json` → `bindings`，共 338 条）：

| 符号 | 地址 | 来源 |
|---|---|---|
| `__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass` | `0xfffffff0057865cc` | 锚点 |
| `__ZN25IOMobileFramebufferLegacyD2Ev` | `0xfffffff005786618` | 锚点 |
| `__ZN25IOMobileFramebufferLegacy10gMetaClassE` | `0xfffffff006b35940` | 锚点（镜像内为 0，见 §6） |
| `__ZTV25IOMobileFramebufferLegacy` | `0xfffffff005f38560` = vtable − 16 | 锚点 |
| 其余 334 条 `IOMobileFramebufferLegacy::*` | vtable 第 i 项的值 | **动态推导** |

**推导方法（这才是"不硬编码"的部分）**：编译出的
`NativeLegacyDisplay.o` 的 vtable 是一张重定位表，`MachO.vtable_names()` 读该 section 的
`ARM64_RELOC_UNSIGNED`（8 字节、extern）得到「槽位 → 符号名」，再把这个槽位在**已验证 vtable**
里的地址当作符号地址。于是：
方法表不需要抄参考板、不需要任何 per-method 常量；换 OS build 时锚点校验先失败，不会静默绑错。
脚本还会断言「对象里所有未定义的 `…25IOMobileFramebufferLegacy…` 符号都已被绑定」，缺一条即 `SystemExit`。

---

## C. 编译参数

**做法**：复用 XNU 自己的一次编译记录，不手写 include/flags（与 dagu 既有脚本同源）：
`tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json`
—— `UniXNU-dagu/scripts/build-sheng-ufs-dagu.py:114-145` 就是这么做的；
参考板同款：`UniXNU-sheng/scripts/build-gop-legacy-display.py:205-216`。

脚本在记录的基础上替换源文件与 `-o`、丢弃 `-W*`/`-MF`/`-MJ`/`-MD`/`-MP`，再追加：

```
-I <out>                          # 生成的 OriginalLegacyFramebufferABI.h
-I <component>/                  # NativeGOPWire.h / NativeHalfCodes.h / NativeGpuTrace.h / NativeLegacyRequest.h
-I <tree>/.cache/xnu-work/osfmk   # 与参考板一致（build-gop-legacy-display.py:215）
-Wno-unused-parameter -Wno-c99-designator -Wno-reorder-init-list -Wno-deprecated-enum-enum-conversion
```

**宏**：`NativeLegacyDisplay.cpp` 没有必需的 `-D`。可选项与本文结论：
`NATIVE_LEGACY_MACOS`（`:23,165,826,835,901,961,1015,1026`）会引入 IODeviceTreeSupport/OSKextLib
等 macOS 分支，iPadOS 17 目标**不开**；`NATIVE_LEGACY_DEFAULT_SURFACE`（`:1011`）控制默认面发布，
dagu 暂不开（先只求服务注册）；`NATIVE_LEGACY_CANCEL_SWAPS`（`:815`）未开。

**注意（实测）**：本机 clang 不认识 `-Wno-unnecessary-virtual-specifier`
（`warning: unknown warning option`），参考板加了这个开关；本脚本已去掉。

**汇编绑定**：`xcrun clang -target arm64-apple-ios17.0 -isysroot $(xcrun --sdk iphoneos --show-sdk-path) -c`，
与参考板 `build-gop-legacy-display.py:198-199` 一致。

**late 处理**：`llvm-objcopy --remove-section=__DATA,__mod_init_func
--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp`（参考板 `:200-201`）。
实测产物 `NativeLegacyDisplay.late.o` 的 `mod_init` 段计数为 0。

---

## D. board.toml 该怎么配

`GopFramebuffer` 是 `build = []` + `build_stage = "embedded"`（`UniXNU/components.toml:223-224`），所以：

```toml
[components]
include = ["ArmDTPlatform", "ArmCpu", "SoftwareAES", "XnuPrelink", "DarwinBoot",
           "ShengUfs", "RamBlock", "VerifiedRoot", "GopFramebuffer"]   # 整体替换，必须重列

[kernel]
archives = [ ...现有全部条目..., "build-gop-display-dagu.py" ]          # 恰好出现一次

[kernel.embedded_components]
GopFramebuffer = "build-gop-display-dagu.py"
```

依据：
1. **`include` 整体替换**：`UniXNU/docs/reference/components.md:64-66`；现有 8 项见 `UniXNU-dagu/board.toml:13`。
2. **不能只写 `component:GopFramebuffer`**：`archive_plan()` 只把「`build` 非空且 `build_stage=="kernel"`」
   的组件展开成 recipe（`UniXNU/scripts/unixnu/kernel.py:118`），命中 `required` 才 `result.append`
   （`:142-143`）——`component:` 只 mark visited，**静默空转**。
3. **`embedded_components` 是唯一正解**：`kernel.py:119-128` 要求
   (a) 组件已在 `include` 里（`:123-124`）、(b) 命令是字符串且不是 `component:` 前缀、
   (c) 该命令在 `archives` 里**出现且仅出现一次**（`:125-126`）、
   (d) 同 ID 不得再有 `component:` 条目（`:127-128`）。
4. **`archives` 整体替换**：`UniXNU-dagu/board.toml:18-20` 注释已写明，device 列表要重列 arch 层条目。
5. **defconfig**：`UniXNU-dagu/configs/dagu_defconfig` 加 `CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y`
   （现有只有 `CONFIG_XNU_NATIVE_UFS=y`，第 11 行）。改完必须重跑 `defconfig` 再编内核
   （`AGENTS.md §4.1`）。
6. **产物路径必须落在 `build/native-legacy-display/`**：`build-xnu-4k-baseline.sh:682`，否则 `test -f` 直接失败。

---

## E. kernel_args（只取 display，排除 GPU/Metal）

`NativeLegacyDisplay.cpp` 实际解析的开关（行号来自该文件）：

| 参数 | 行 | dagu 建议 |
|---|---|---|
| `vsync=<Hz>` | `:115`（解析）、`:1048`、`:1144` | 开，`vsync=60`（无 DPU/DSI 时只是定时器近似） |
| `vsync-fixed=1` | `:579` | 开（固定间隔，不依赖硬件 vblank） |
| `offline-legacy-pm=1` | `:531` | 开 |
| `offline-legacy-phase=4` | `:533` | 开（阶段门，参考板起点） |
| `offline-legacy-register=1` | `:561` | 先关，服务能起再加 |
| `offline-legacy-gop=1` | `:993` | 先关，等 `mapDeviceMemoryWithIndex(0)` 验证过 |
| `offline-legacy-transfer=1` | `:603` | 先关（CPU 上屏阶段） |
| `offline-legacy-validate=1` | `:912` | 先关 |
| `offline-legacy-cpu-present=1` | `:796` | 先关 |
| `offline-legacy-retire` | `:795` | 先关 |
| `fb-half=<n>` | `:137`、`:273` | 关（半浮点面格式，属 GPU 路径语义） |

**排除项（GPU/Metal 线停着）**：sheng 清单里的 `fb-gpu=1`、`dpu-scanout=2`（`:305`，显示管道自己取面）、
`gpu-metal=1`、`gpu-power=9`、`gpu-dcvs=1`、`gpu-addon=1`。`dpu-scanout` 虽在本文件里解析，但语义是
让显示管道直接取面（GPU 侧能力），dagu 不开。sheng 的完整清单见
`UniXNU-sheng/board.toml:60`（`[payload] kernel_args` 一行）。

`vsync<60` 时不会补发 `IOMFBDisplayRefresh`（参考板审计 `build-gop-legacy-display.py:165-176` 的
slot-301 说明），所以 `vsync` 取 60 而不是 0。

---

## 6. 未确定（诚实清单）

1. **`gMetaClass` 的内容**：`0xfffffff006b35940` 在 candidate 里是 8 个零字节，原始 kernelcache
   同址（+0x1000000）**也是零**。所以该地址只能由参考板的运行期观测（metaclass 返回值）背书，
   静态无法再证；绑定它是否在 dagu 上成立，需要真机/`gdb-stop` 级别的观测。
2. **实例大小 `0x18a0`**：来自参考板运行期 `getClassSize()`，本次没有在 dagu 上重新取证。
3. **类内字段偏移**（5472/5480/5488/5592/5608/5808/5812、request 的 2960/2968/2624…）：
   照抄参考板审计结论，未在 dagu 上重新推导。
4. **内核能否链接成功**：本次**未跑内核构建**（任务约束）。`-DXNU_NATIVE_LEGACY_DISPLAY=1`
   的实际链接、`bsd_init.o` 里的 `native_legacy_display_late_probe()` 调用（arch 补丁
   `UniXNU/patches/xnu/offline-legacy-start.patch:9-14`，登记于
   `UniXNU/profiles/arch/arm64/patches/xnu/series:35`）都未验证。
5. **`NativeGOPPresenter.cpp`**：只在 `--with-presenter` 下编译，本次未编、未验。
6. **`libGopFramebuffer.a`（非 late）**：全树找不到生产方或消费方；如果某条 payload/prelink
   路径将来需要它，本次没有证据。
7. **GOP 物理区 `0x9C000000` 的映射**：属 dagu 既有未知项（bank0 非 owned DRAM），
   `startHardware()` 要求 `mapDeviceMemoryWithIndex(0)` 的 `physicalAddress/length` 精确匹配
   （`NativeLegacyDisplay.cpp:1000-1003`），未实测。
8. **`__DATA_CONST` 只有 74% 与 kernelcache 同址字节相同**（重定位预期所致），
   运行期是否完整可用未验证。

---

## 附：一处必须记录的偏差

`UniXNU-dagu/scripts/build-sheng-ufs-dagu.py:11-17` 的 docstring 说「15 个
`IOBlockStorageDevice::*` 符号被绑到内核已有地址」，但**代码里没有任何 `.set` 绑定**：
它改为把公开源码编进归档（`:155-180`），并且自己在 `:240` 打印
`(source-compiled base, no address bindings)`。该脚本首个提交（`2a9391a`）起就是这种状态。
所以 dagu 在 late-archive 上的"地址绑定先例"只存在于注释里，本次显示脚本的绑定与推导
是重新实现的，不是照搬。

---

## 7. 阶段 1 结果（链接 + 启动准备完成）

新增 `UniXNU-dagu/package/DaguDisplayGlue.cpp`：定义 `NativeLegacyDisplay.cpp:28-121` 声明、
组件自身不实现的 33 个板级符号。语义（文件头注释同样写了）：

- 观测类（`*_observed`、`swap_stage`、`client_enter`、`vsplit` 等）空实现；
  `native_gpu_trace_enabled` 返回 0、`native_gpu_trace_record` 空（GPU trace ring 关）；
  `native_adreno_fences*` 返回 false（不跟踪 fence）。
- `native_legacy_surface_*` 全部返回 0 / `nullptr` ⇒ 校验器拒绝每个 swap——当前没有帧要上屏，这是正确行为，
  阶段 2 有了真实 surface 来源再实现。
- `native_legacy_prepare_scanout` / `native_legacy_gpu_offer` / `native_legacy_set_refresh_properties` 返回 false
  （不做直扫、不做 GPU 交接、不代家族发布 refresh）。
- `native_legacy_gop_mapping_observed` 返回 **true**：调用方已在 `NativeLegacyDisplay.cpp:1002-1003` 证过
  映射地址/长度，返回 false 会让 `startHardware()` 直接 false（`:1010`）。
- `native_legacy_backend_guard` → `panic(...)` 后 `__builtin_unreachable()`（七个 guarded leaf 靠它不返回）。
- `native_legacy_display_probe` / `native_legacy_display_late_probe` 空函数（阶段 2 的真正内容）。

`build-gop-display-dagu.py` 现在把 glue 编进**同一个** archive，并把 glue 写进 `build-report.json`
的 `source_sha256`（否则 `build-xnu-4k-baseline.sh:690-693` 会拒链）。glue 路径从 `UNIXNU_DEVICE`
取：内核构建在 `kernel.py:151` 设置它，而脚本是从 `tree/scripts/` 被调用的，`__file__` 指向构建树、
不能用来定位设备仓库（第一次跑就因此报 `tree/package/DaguDisplayGlue.cpp missing`）。

### 7.1 绑定集合的关键修正（154 duplicate symbols）

第一版把 vtable 的 358 个槽**全部** `.set` 绑定，链接报
`ld: 154 duplicate symbols for architecture arm64`（如 `IOService::applyToProviders`、`IOService::Dispatch`）。
原因：roster 从 `IOService` 继承的方法槽在 vtable 里指向**内核自己的**符号；
`original-bindings.o` 再用 `.set` 定义同名绝对符号，就与 `IOService.cpo` / `IOService.iig.cpo` 撞车。

修正后的规则（脚本 `build_bindings()`）：
- 只绑定名字含 `25IOMobileFramebufferLegacy` 的原始族符号：**180** 条；
- 其余 **154** 条原生槽不产生定义，只**校验**——`kernel.macho` 符号表里该符号的地址必须等于该槽地址，不等即失败；
- 若某槽两者都不是（名字既非原始族也不在候选符号表），直接失败，不允许"来历不明"的槽。

这与参考板一致（`UniXNU-sheng/scripts/build-gop-legacy-display.py:134-142` 把这类槽记为 `native` 只做断言）。

### 7.2 构建结果

```
REAL_RC=0        （grep -c "Undefined symbols|duplicate symbol" = 0）
kernel.macho  sha256 9e7b13c010ab6cbcb9e98902ad035025e9df8d9e60420c888ce1e87aa825994b
payload.img    sha256 040586954b2f89e4b16e440b518771198ada6e7974e2e2acf983eb93948011e4
boot.img       sha256 df3c567bd4b5009881facca4911d1a2eed844547a00be18e86ea9c430935d316
verify-boot-artifacts: OK
注入的 kernel_args: offline-mobile-graphics-load=1 vsync=60 vsync-fixed=1 offline-legacy-pm=1 offline-legacy-phase=4
```

同一次构建里 **prelink 也通过了**（`emit_prelink.py` 的 `--root com.apple.iokit.IOMobileGraphicsFamily`
成功产出 candidate，早前 `Original executable bytes changed` 的失败未复现）。

### 7.3 一个引导性注意

archive 脚本在同一次 `build-all.sh kernel` 里**先于**内核构建执行，因此它的锚点校验对象是
**上一次**的 `kernel/kernel.macho`。换 kernelcache、改 prelink roots 之后，第一次构建的校验用的是旧 candidate；
地址不变的假设在本板上成立（同一个 21H461 原始 kernelcache、固定 slide），但这条顺序依赖要记住。

---

## 8. 阶段 2 设计（草案，本轮未实现）

### 8.1 两个注册入口及其调用点

| 入口 | 调用点 | 前置条件 |
|---|---|---|
| `native_legacy_display_probe(void)` | `UniXNU/patches/xnu/offline-component-load-probes.patch:79-80` | `offline-mobile-graphics-load=1` 已装载原始族（`native_mobile_graphics_load_status==0`）且 `offline-legacy-register=1` |
| `native_legacy_display_late_probe(void)` | `UniXNU/patches/xnu/offline-legacy-start.patch:9-14` | `(DEVELOPMENT||DEBUG) && XNU_NATIVE_LEGACY_DISPLAY`，在 `bsd_autoconf()` 的 `IOKitBSDInit()` 之后 |

### 8.2 参考实现到底做了什么（`UniXNU-sheng/package/LegacyDisplayProbe.cpp`，740 行）

1. `native_legacy_display_probe`（`:494-520`）：
   - `if(native_legacy_stage) return;`（只跑一次，二次 postModLoad 会重复注册 metaclass）；
   - `OSMetaClass::preModLoad(g_kernel_kmod_info.name)` → 调
     `__GLOBAL__sub_I_NativeLegacyDisplay.cpp`（`:18` 用 `__asm__` 别名声明）与 presenter 的同类初始化器
     → `OSMetaClass::postModLoad(handle)`；
   - `PE_current_console()` 几何校验 → `native_legacy_display_allocate()` → `getMetaClass()->getClassSize()`
     → `metaCast("IOMobileFramebufferLegacy") && metaCast("IOMobileFramebuffer")` → `display->init()`；
   - `offline-legacy-phase` ∈ {2,3,4} 时把对象存进 `pendingLegacyDisplay`，否则立刻 `release()`。
2. `native_legacy_display_late_probe`（`:617-739`）：
   - 起诊断线程把 `native_legacy_properties[4096]`（IOKit 序列化）刷到日志；
   - 跑本板其它探测（sheng 混了 20+ 个：touch/wifi/adsp/audio/backlight…，dagu 只留 display）；
   - `OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface")` +
     `waitForMatchingService(IOCoreSurfaceRoot | IOSurfaceRoot, 5 s)`；
   - 用 `IODeviceMemory::withRange(video.v_baseAddr, rowBytes*height)` 建**普通 IOService nub**
     （`setName("NativeGOPFramebuffer")`，attach 到 `IOService::getResourceService()`，start）；
   - 按 `offline-legacy-phase` 分流：`4` → 再挂到 `/arm-io`（`device_type="display-subsystem"`、名字 `gop-display`）
     然后 `probe/attach/start`，成功后 `activeLegacyDisplay` 常驻；`3` → 走 `native_gop_presenter_create()`；
     其他 → 仅 `probe/attach/start`；
   - 任一步失败整体回滚（`stop`/`detach`/`release`）。
   - `fb-gpu=1` 时才额外建 GPU hand-off presenter，且**挂在 `getResourceService()` 下而不是显示节点下**
     （`:714-716` 注释：原版显示代码会枚举那个节点的子节点，SpringBoard 因此找不到显示）。

### 8.3 dagu 版的设计（建议顺序）

依赖符号：`g_kernel_kmod_info`（`<mach/kmod.h>`）、`OSMetaClass::preModLoad/postModLoad`、
`PE_current_console`、`native_legacy_display_allocate`（组件已导出，`NativeLegacyDisplay.cpp:1229`）、
`__GLOBAL__sub_I_NativeLegacyDisplay.cpp`（我们 late 归档里 `--globalize-symbol` 出来的符号，**必须**用
`__asm__` 别名引用，写 C++ 名字链不上）。

- **P1（先补两个未确定项）**：只做 probe 的 `preModLoad → static_init → postModLoad → allocate → init`，
  不 attach。判据：`postModLoad` 返回 0；`getClassSize()==0x18a0`；`metaCast("IOMobileFramebufferLegacy")` 成立。
  这一步同时验证本笔记 §6.1 的 `gMetaClass` 绑定（0xfffffff006b35940）与 §6.2 的实例大小。
- **P2**：late probe 建 nub + attach resource service + `probe/attach/start`（`offline-legacy-phase=4`），
  验证 `startHardware()` 的 GOP 映射等式（`NativeLegacyDisplay.cpp:1000-1003`，物理 `0x9C000000`、`6400*2560`）。
- **P3**：加 IOSurface 等待与 `--with-presenter`（`NativeGOPPresenter.cpp` 需一起编进 archive）。
- **P4**：`vsync` 定时器（现在 glue 里 `native_legacy_vsync_notify` 是空的）与
  `native_legacy_set_refresh_properties`（现在返回 false）。
- **glue 拆分**：`package/DaguDisplayGlue.cpp` 保留观测/守卫；新增 `package/DaguDisplayProbe.cpp` 承载两个入口，
  两者都编进同一个 archive（`build-report.json` 的 `source_sha256` 同时列上）。

### 8.4 dagu 特有的未知点（阶段 2 必须先验）

1. `/arm-io` 是否存在：dagu 的 DTS 只有内存节点（`AGENTS.md §1.2` 的「UFS 节点一加就冻死」同样适用于显示），
   `IORegistryEntry::fromPath("/arm-io")` 取不到时 phase=4 的 DT 挂载要退化为 phase 3 语义。
2. `IODeviceMemory::withRange(0x9C000000, 6400*2560)` 只是描述；真正映射由 `startHardware()` 的
   `mapDeviceMemoryWithIndex(0)` 校验，bank0 能否映射仍未验证。
3. `IOSurface`/`IOCoreSurfaceRoot` 在 dagu 的 prelink roots 里已包含（`--root com.apple.iokit.IOSurface`），
   但 `waitForMatchingService` 的 5 秒窗口在 dagu 的启动速度下是否够，未知。

---

## 9. 阶段 2 · P1 + P2 实现（本轮）

`UniXNU-dagu/package/DaguDisplayGlue.cpp` 现在实现两个入口（其余 31 个符号维持阶段 1 语义，
`native_legacy_backend_guard` 仍是 `panic()`）：

### 9.1 P1 `native_legacy_display_probe()` —— 只观测，不注册

- `OSSymbol::withCString("IOMobileFramebufferLegacy")` →
  `OSMetaClass::getMetaClassWithName(name)`（签名见 `libkern/libkern/c++/OSMetaClass.h:1105`，
  参数是 `const OSSymbol *`，不是 C 字符串）。
- 打印四项并各自给 `match=`：
  1. metaclass 指针 vs 编译期绑定地址 `0xfffffff006b35940`；
  2. `getClassName()` 与 `getClassSize()` vs `0x18a0`；
  3. `getSuperClass()` 的名字与大小；
  4. 一直走到根类的名字，再打 `IOService::metaClass->getClassSize()`（应为 0x88）。
- 不做 `preModLoad`/`postModLoad`、不 `alloc`、不发布任何服务。
- 触发条件：arch 补丁 `offline-component-load-probes.patch:75-81` —— 需要
  `offline-mobile-graphics-load=1`（kext 装载成功，`native_mobile_graphics_load_status == 0`）
  **且** `offline-legacy-register=1`。后者此前不在 dagu 的 kernel_args 里，
  本轮已在 `board.toml:173` 补上（否则 P1 一行都不会打）。

### 9.2 P2 `native_legacy_display_late_probe()` —— 只造 nub

- `PE_current_console()` 取几何，按参考板的同一组条件校验（32bpp、未旋转、≤16384、
  `stride ≥ width*4`、`bytes = stride*height ≠ 0`），并把 base/几何/字节数打印出来。
- `IODeviceMemory::withRange(base, stride*height)` → `OSArray` →
  `nub = new IOService` → `setDeviceMemory(ranges)` → `setName("NativeGOPFramebuffer")` →
  `attach(IOService::getResourceService())` → `start(parent)`。
- **不挂 `/arm-io`**（phase=4 那条留到 P3）、**不 attach 显示对象**、失败整体回滚并打印
  `no framebuffer node published`。
- 触发条件：arch 补丁 `offline-legacy-start.patch:9-14`，在 `bsd_autoconf()` 的
  `IOKitBSDInit()` 之后，无额外 boot-arg 门槛（`XNU_NATIVE_LEGACY_DISPLAY=1` 即调）。

### 9.3 真机上该看的日志行

```
DAGU-DISPLAY P1: IOMobileFramebufferLegacy metaclass 0xfffffff006b35940 (expected ...) match=1
DAGU-DISPLAY P1: name=IOMobileFramebufferLegacy classSize=0x18a0 (expected 0x18a0) match=1
DAGU-DISPLAY P1: parent=IOMobileFramebuffer parentSize=...
DAGU-DISPLAY P1: root=... rootSize=... IOServiceSize=0x88
DAGU-DISPLAY P2: video base=0x9c000000 1600x2560 stride=6400 depth=32 rotate=0 bytes=0xfa00000
DAGU-DISPLAY P2: parent=... nub=... memory=... ranges=...
DAGU-DISPLAY P2: nub attach=1 start=1
```

判读：
- `P1` 第一行 `match=0` 或整行缺失 ⇒ 地址推导/kext 装载有问题，**停**，不要进 P3；
- `classSize=0x18a0 match=0` ⇒ 实例大小（本笔记 §6.2 的未确定项）被证伪，同样停；
- `P2` 的 `attach=1 start=1` 才说明 nub 真的挂上了 resource service；`attach=0` 要配合
  `parent=` 是否为空来看（resource service 在 `IOKitBSDInit()` 之后才存在，本入口的调用点保证它已存在）。

### 9.4 构建结果（P1+P2）

```
KERNEL_RC=0  BOOT_RC=0  （Undefined symbols / duplicate symbol 均为 0）
kernel/kernel.macho  13af9c08e2769be12bba1a326bef357ab60ea31592a4536477898b66f63ecead
boot/boot.img        678858343ca1f9442e6ff18e2dedf048b39419f998f29acea202c35588da2d60
payload.json kernel_args 含 offline-legacy-register=1
符号已进内核：_native_legacy_display_probe @0xfffffff00bfd2e44、
              _native_legacy_display_late_probe @0xfffffff00bfd2fd8、
              _native_legacy_backend_guard @0xfffffff00bfd32b8
```

---

## 10. 阶段 2 · P3：让显示对象发布成服务（本轮）

### 10.1 做了什么

`package/DaguDisplayGlue.cpp` 在**同一个文件**里把 P1 扩成「观测 + 注册 + 取对象」，并让
`native_legacy_display_late_probe` 在 P2 的 nub 上把显示接上去：

1. **注册（`native_legacy_display_probe` 内，P1 打印之后）**
   - `OSMetaClass::preModLoad(g_kernel_kmod_info.name)`；
   - 调 `__GLOBAL__sub_I_NativeLegacyDisplay.cpp`（`extern "C" ... __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp")`；
     该符号正是我们 late staging 用 `--globalize-symbol` 提出来的，写 C++ 名字链不上）；
   - `OSMetaClass::postModLoad(handle)`（返回 true 表示失败，参考板同样判据）；
   - `native_legacy_display_allocate()`（组件导出，`NativeLegacyDisplay.cpp:1229`）→ `display->init()`；
   - 成功则存进 `daguPendingDisplay`，留给 late probe。
2. **接上并发布（`native_legacy_display_late_probe` 内，P2 之后）**
   - `display->probe(nub,&score)` → 必须返回 `this`；
   - `display->attach(nub)`；
   - `display->start(nub)`。`start()` 会走 `startDisplay()` → `IOMobileFramebufferLegacy::start()`
     （原始代码，经 `.set` 绑定），原版 start 会调虚函数 `registerService()`，
     命中组件的覆写（`NativeLegacyDisplay.cpp:560-568`）：该覆写在
     `offline-legacy-register != 1` 时**直接 panic**，等于 1 时调 `IOService::registerService()` 发布。
   - 发布证据用 `getRegistryEntryID()`：非 0 即进入了 IORegistry。
   - 失败路径：`probe` 不返回 self / `attach` 假 / `start` 假 → 打印完整状态并 `detach`，**不继续**、不 panic。
3. **`/arm-io` 挂载仍未做**（phase=4 的 DT 那半段留到 P4）。

### 10.2 新增日志与判读

```
DAGU-DISPLAY P3: preModLoad handle=0x... kext=...
DAGU-DISPLAY P3: own initializer run, postModLoad failed=0
DAGU-DISPLAY P3: display=0x... class=NativeLegacyDisplay size=0x18a0 init=1
DAGU-DISPLAY P3: probe=0x... self=0x... score=...
DAGU-DISPLAY P3: attach=1 provider=0x...(IOService)
DAGU-DISPLAY P3: start=1 publish=1 entryID=0x... class=NativeLegacyDisplay
DAGU-DISPLAY P3: provider=0x...(IOService) nubProvider=0x...(IOPlatformExpertDevice) name=...
```

- `postModLoad failed=1` ⇒ 类注册没成功（多半是重复注册或 kext id 不对），停。
- `size` 不是 `0x18a0` ⇒ roster 布局与真实类不符，停。
- `attach=0` / `start=0` ⇒ 看同行的 `provider=` 与组件自身日志
  （`NativeLegacyDisplay: display attributes not published` 之类）；此时服务不会发布，
  SpringBoard 仍会 `sig=5`，属预期。
- `publish=1` ⇒ 判据达成；下一步（P4）才做 `/arm-io` 与 refresh/vsync 的实际内容。

### 10.3 已知风险

1. `NativeLegacyDisplay::registerService()` 在 `offline-legacy-register != 1` 时 panic
   （`NativeLegacyDisplay.cpp:561-562`）。dagu 的 kernel_args 已带 `=1`，但**任何**改动该参数都会让
   P3 变成 panic 而不是失败返回。
2. 原版 start 走到的未分类槽仍会由 `native_legacy_backend_guard` panic——这是设计使然，
   真机若在 P3 期间 panic，日志里会有 `leaf=<n>`，那就是那个槽第一次被调用。
3. `native_legacy_set_refresh_properties` 仍返回 false；vsync=60 时组件不会调用它
   （`NativeLegacyDisplay.cpp:566` 的 `hz>60` 条件），所以不影响本轮。

### 10.4 构建结果（P3）

```
KERNEL_RC=0  BOOT_RC=0  （Undefined symbols / duplicate symbol 均为 0）
kernel/kernel.macho  efdad4c6d1cf160483fae6e02b9a82ad52854ed98fe24aa78d98812134caebec
boot/boot.img        ed535eb071a2f365b03bba5e6aaf7862e0f991dc55d04f349633187a03023d9f
__GLOBAL__sub_I_NativeLegacyDisplay.cpp @0xfffffff00bfd2d58 （S，已 globalize，asm 别名可用）
_g_kernel_kmod_info @0xfffffff00c0aabe0，P3 的 12 条格式串已进内核
```

真机判据：`P3: attach=1 publish=1`；`publish=0` 时看同行的 `start=`/`provider=` 与组件自身日志。

---

## 11. 阶段 2 · P3 定位：observer 埋点（本轮）

真机 P3 结果：`attach=1`、`start=0`、`publish=1`（entryID `0x100000188` —— 注意这是
`attach` 进 IORegistry 拿到的 entry ID，不是服务已发布的证据；`publish` 判定要改用
`IOService::isRegistered()` 或匹配测试，下一轮再修）。

### 11.1 改了什么（只动 `UniXNU-dagu/`）

`package/DaguDisplayGlue.cpp` 的观测函数从空实现改成「记录 + 打印前 3 次」，前缀
`DAGU-DISPLAY OBS:`，并各留一个总数；`start` 失败时一次性打印总数：

```
DAGU-DISPLAY OBS: gop_mapping_observed(provider=… map=…) phys=0x… len=0x… 1600x2560 call=1
DAGU-DISPLAY OBS: pm_observed(step=1 b=0xe00002d8 c=0x0 call=1)
DAGU-DISPLAY OBS: registration_observed(registryID=… …)
DAGU-DISPLAY OBS: swap_stage(a=… b=… c=… call=1)
DAGU-DISPLAY P3: totals gop=… pm=… registration=… swap_stage=…
```

另外把 `PE_Video.v_display` 加进了 P2 行：`startHardware()` 用它算 `primary`
（`NativeLegacyDisplay.cpp:1009`），而 `startDisplay()` 的电源段在 `!primary` 时直接
`return false`（`:534`）——这是"start 失败但组件不报原因"的最可能分支。

### 11.2 判读表（真机日志 → 具体行）

| 观测 | 指向 |
|---|---|
| 一条 OBS 都没有 | 失败在 `IOMobileFramebufferLegacy::start()` **内部**，且没到 `startHardware()`（`:524` 直接返回 false） |
| 只有 `gop_mapping_observed`，没有 `pm_observed` | `startHardware()` 已执行并通过（我们恒返回 true），但原版 `start` 在 `:524` 之后、PM 段之前返回 false |
| `pm_observed(step=1, b=0xe00002d8)` 恰好一次 | `:535`（`:544` 需要 `logicalPM==false`，而 `:543` 是 `initialized`，init 成功后为 true）。`:535` 的四个条件里 enabled=1、phase=4、provider/bootMapping 均已证，只剩 **`!primary`**（`v_display != 1`） |
| `pm_observed(step=1, b=0x0)` 后跟 `step=2, b≠0` | `registerPowerDriver` 成功、`changePowerStateToPriv(1)` 失败 → `:548` |
| `registration_observed` 出现 | 已经走到 `registerService()`（说明 start 成功），与 `start=0` 互斥，出现即说明判断顺序有误 |
| `swap_stage` 出现 | 已经进入换帧路径（本轮不该出现） |

### 11.3 已知需要修正的一点

P3 的 `publish=` 目前用 `getRegistryEntryID()!=0` 判定。`attach()` 一旦成功对象就进了
IORegistry，entry ID 立刻非 0，因此 `publish=1` 并不代表 `registerService()` 跑过
（本次真机的 `0x100000188` 就是这样来的）。

`IOService` **没有** `isRegistered()`（`iokit/IOKit/IOService.h` 里搜不到），所以正确做法是：
在 `native_legacy_registration_observed()` 里置一个 `gPublished` 标志并打印，因为组件在
`NativeLegacyDisplay.cpp:567` 调完 `IOService::registerService(options)` 后**立刻**回调它。
下一轮把 `publish=` 改成读这个标志，并顺带打印 `IOMFBNumLayers` 属性是否已设置
（`publishOneLayer()` 在 `start()` 里无条件执行，可作 start 是否走到底的第二证据）。

### 11.4 构建结果（observer 埋点轮）

```
KERNEL_RC=0  BOOT_RC=0  （Undefined symbols / duplicate symbol 均为 0）
kernel/kernel.macho  5894fa9d5f82263b64e5ce0eb7f5ecaad71a22c73efe7a3865bddab07ff98971
boot/boot.img        75d2dcf71fde177ed2898cf26b914cf5fad5bd5e6969e6f3dff3731b789e07fc
内核里已有 3 条 OBS 格式串与带 v_display 的 P2 行
```

---

## 12. 父类 `IOMobileFramebufferLegacy::start` 反汇编结论（本轮，只分析不改码）

对象：`out/dagu/ipados-17.7.11-21H461/dagu/kernel/kernel.macho`（真机正在用的那个）。
函数：vtable slot 86 = `0xfffffff0057872e8`（vtable `0xfffffff005f38570`，属于族
`__TEXT_EXEC 0xfffffff00576c000+0x36f74`）。

### 12.1 唯一一处对 provider 的判定

| 地址 | 指令 | 含义 |
|---|---|---|
| `0x7872e8` | `sub sp,sp,#320` / 存 x0,x1 | 入口：x0=this(display)，x1=provider |
| `0x787324/0x787330` | `stur x0,[x29,#-104]` → `str x8,[sp,#104]` | 把 **this** 放进 `[sp,#104]` |
| `0x787378` | `ldr x8,[x8,#704]` | 从 vtable 取 slot 88（704 = 88×8） |
| `0x787380` | `blr x8`（x0=this，x1=provider） | 调用 **`IOService::open(provider)`** |
| `0x787384` | `tbnz w0,#0,#28` | open 返回 true 才继续（跳到 `0x7873a0`） |
| `0x78738c-0x787398` | `mov w8,#0` … | 失败时置 0 |
| `0x78739c` | `b 0xfffffff005788118` | 跳到返回 **false** 的收尾 |

slot 88 的符号（candidate 符号表精确命中）：
`0xfffffff00bed6aac = __ZN9IOService4openEPS_jPv`（`IOService::open(IOService*,IOOptionBits,void*)`）。
slot 84 = `__ZN9IOService15registerServiceEj`（native），slot 89/90/91 = close/isOpen/handleOpen，均为 native。

### 12.2 父类 start 里没有任何"认 provider 类型/属性/资源"的代码

该函数（`0x7872e8` 起 0x700 字节）里**全部** BL 只有 6 条，且全在族内：

```
0x78734c → 0xfffffff0057a26f8     0x78746c → 0xfffffff0057a26f8
0x7873d0 → 0xfffffff0057a26f8     0x78750c → 0xfffffff0057a2e6c
0x7873fc → 0xfffffff0057a27b8     0x78742c → 0xfffffff00577b694
```

没有 `OSMetaClass::allocClassWithName`、没有 `metaCast`/`OSDynamicCast`、没有
`getProperty`/`copyProperty`、没有 `getWorkLoop`、没有 `mapDeviceMemoryWithIndex`/
`getDeviceMemoryWithIndex`、也没有对 provider 的 `open()`。
`0x7873a0` 之后是模式表构建（`0x408` 步长、`0x4080` = 16×0x408、写 `this+6088`），不再有 provider 相关分支。

### 12.3 `IOService::open` 的失败条件（同一棵 XNU 源码）

`iokit/Kernel/IOService.cpp:3501-3545`：

1. `lockForArbitration(false)` 失败；
2. `__state[0] & kIOServiceInactiveState` 非零；
3. `forClient->reserved->uvars->userServer` 存在且 `serviceOpen()` 失败（裸 `IOService` 没有 userServer，排除）；
4. `handleOpen(forClient,options,arg)` 返回 false —— 而
   `handleOpen`（同文件 `:3560-3580`）的实现是 **`ok = (NULL == __owner)`**，
   即**这个服务对象必须没有被任何人 open 过**。

`__state[0]` 只在 terminate 路径被置 inactive（`IOService.cpp:2568/2625`），`init()` 不置位。

### 12.4 两条修法的判定

- **(A) 换 nub 的类：没有依据。** 父类不认类名、不读 DT 属性、不碰 provider 的资源；
  唯一交互是把 this 以 provider 为 client 打开。换 `AppleCLCD`/`AppleDisplayPipe` 之类不会改变这个结果。
- **(B) 补齐状态：方向正确但需先定位是哪一条。** 我们的胶水从未对 display 调 `open()`，
  所以要么 `__owner` 已被别人占用，要么仲裁锁/inactive 之一失败。
  最小验证：在 `display->start(nub)` 之前打印 `display->isOpen(nullptr)` 与 `display->isInactive()`；
  也可以先自己 `display->open(nub)` 看返回值，再 `close(nub)` 配对。这三条能一次性区分 4 个失败条件。

### 12.5 顺带确认

`IOService::start()`（native）在父类 start 里**没有被调用**——族自己完成 start，不调 super。
所以 `registerService()`（slot 84，我们的子类覆写）在本调用链里不会被触发，
上一轮 `publish=1` 的读数确实不可信（与 §11.3 的结论一致）。

---

## 13. P3 二分诊断：`open()` 到底为什么失败（本轮，只观测）

`package/DaguDisplayGlue.cpp` 在原版 `start()` 之前加了三行诊断（不改判定）：

```
DAGU-DISPLAY P3: before start isOpen=%u isInactive=%u providerOpen=%u owner=0x%llx
DAGU-DISPLAY P3: selfopen=%u owner-after-open=0x%llx
DAGU-DISPLAY P3: after self close isOpen=%u owner=0x%llx (start follows)
```

`owner` 是 `IOService` 的 `__owner` 字段指针，偏移 **+64**：来自
`IOService::handleOpen` 的反汇编（`0xfffffff00bed6da4: ldr x2,[x0,#64]` 判空、
`0xfffffff00bed6de4: str x19,[x20,#64]` 置位、`0xfffffff00bed6e08: str xzr,[x0,#64]` 清除）。
本版 XNU 没有 `getOpenCount()`（`iokit/IOKit/IOService.h` 只有 `isOpen(const IOService*)`
与 `isInactive()`），所以没打。

### 13.1 判读表

| 观测 | 结论 / 下一步 |
|---|---|
| `isOpen=0 isInactive=0 owner=0x0`，`selfopen=1`，随后 `start=1` 且出现 `OBS: gop_mapping_observed` | 上轮失败属**瞬时状态**；固定为「先自 open/close 一次再 start」，不再需要其它改动 |
| `selfopen=1`、`owner` 归零，但原版 start 仍 `start=0` 且 OBS 全 0 | `open` 的另外两个条件之一：`lockForArbitration(false)` 失败（仲裁队列）或 inactive 位；下一步直接反汇编 `IOService::open` 的仲裁失败出口确认 |
| `selfopen=0` 且 `owner!=0` | 有别人先 open 了该对象；要查是谁（我们的 `attach()` 不 open，需再看原版 `start` 之前的调用链） |
| `isInactive=1` | `init()` 后对象即为 inactive；补状态复位（`registerService` 之前必须先清 inactive） |
| `providerOpen=1` | nub 被别人 open；虽与父类判定无关（父类 open 的是 this），但会影响后续 `IOMobileFramebufferUserClient` 的 open 语义 |

### 13.2 为什么不是 provider 的类/属性

已在 §12 用反汇编排除：父类 `start` 内 6 条 BL 全在族内，唯一 native 交互是
`[vptr+704]`（slot 88 = `IOService::open`）这一次虚调用；没有任何类名、DT 属性或
device-memory 查询。所以本轮的诊断只围绕 `open` 的四个失败条件展开。

### 13.3 构建结果（open 二分诊断镜像）

```
KERNEL_RC=0  BOOT_RC=0  （Undefined symbols / duplicate symbol 均为 0）
kernel/kernel.macho  ce6281dca17cbeab2b58cbdab05d5d7845dd45556105c083b0435202388ee01e
boot/boot.img        b0bd6b40ce2a6153b2bd3b351940c8bd45c82b8472920aba1e63778c464d7acc
```

---

## 14. `open()` 门闸的逐条指令（本轮，只观测/复现）

### 14.1 原样指令（candidate `kernel.macho`，族 `__TEXT_EXEC`）

```
0x787348: 9102f400  add   x0, x0, #189
0x78734c: 94006ceb  bl    #111532            ; -> 0xfffffff0057a26f8（跨镜像 veneer，日志）
0x787350: b9405fea  ldr   w10, [sp, #92]
0x787354: f94033e8  ldr   x8,  [sp, #96]     ; x8 = 对象 vptr 常量（vtable+16）
0x787358: f94037e0  ldr   x0,  [sp, #104]    ; x0 = this（display）
0x78735c: 52801549  mov   w9,  #170
0x787360: 3818f3a9  sturb w9,  [x29, #-113]
0x787364: b201f3eb  mov   x11, #-6148914691236517206
0x787368: f81803ab  stur  x11, [x29, #-128]
0x78736c: f81803bf  stur  xzr, [x29, #-128]
0x787370: b817c3aa  stur  w10, [x29, #-132]
0x787374: 3817b3a9  sturb w9,  [x29, #-133]
0x787378: f9416108  ldr   x8,  [x8, #704]    ; slot 88 = IOService::open
0x78737c: f85903a1  ldur  x1,  [x29, #-112] ; x1 = provider
0x787380: d63f0100  blr   x8
0x787384: 370000e0  tbnz  w0, #0, #28       ; true -> 0x7873a0
0x787388: 14000001  b     #4                ; false -> 0x78738c
```

收尾（假分支跳 0x788118）：

```
0x788118: 385a73a8  ldurb w8, [x29, #-89]   ; 这个函数的返回值槽
0x78811c: 12000100  and   w0, w8, #0x1
0x788120: a9537bfd  ldp   x29, x30, [sp, #304]
0x78812c: d65f03c0  ret
```

### 14.2 `w2`/`x2` 与 `x3` 的事实

- **整个 `start` 函数里没有任何指令写 `x2`/`w2` 或 `x3`**：唯一被写的是 x0、x1、x8、x9、x10、x11 与栈槽。
- `0x78734c` 的 `bl` 落到 `0xfffffff0057a26f8`，那里是 **跨镜像 veneer**
  （`adrp x16,… ; ldr x16,[x16,#…] ; br x16`），即调用原生内核里的日志函数；
  日志是可变参调用，**x0–x18 全部调用者保存**，所以 `blr` 时的 `w2`/`x2` 是这次日志调用留下的残值。
- 结论：父类调 `open` 时 `options`/`arg` 确实是"脏值"，不是 0。

### 14.3 但"脏 options 导致失败"与源码矛盾

`IOService::handleOpen`（`iokit/Kernel/IOService.cpp:3560-3580`）：

```cpp
ok = (NULL == __owner);
if (ok) { __owner = forClient; }
else if (options & kIOServiceSeize) { ... }
```

`options` **只在 `__owner != NULL` 的分支里被读取**。上一轮真机已证 `owner=0x0`，
所以脏 options 不可能让这次 `open` 返回 false。

⇒ 因此更可能的情况是：**open 门闸其实通过了**，失败发生在 `start` 内部更后面的检查
（`0x7873a0` 之后：全局指针判定、`0x7873f8` 调用的返回值写入 this+6298、
`0x78742c` 调用返回值写入 this+6088、以及 0x7474 起的模式表构建）。

### 14.4 本轮为此加的观测（不改判定）

1. **复现父类的调用形状**（验证 §14.3 的判断）：
   ```
   DAGU-DISPLAY P3: open(options=0x1)=%u
   DAGU-DISPLAY P3: open(options=0xdeadbeef)=%u
   DAGU-DISPLAY P3: open(options=0xffffffff)=%u
   ```
   每次成功即 `close` 复位。若三个都成功 ⇒ 脏 options 无关（与源码一致），
   若脏值失败 ⇒ 说明 `handleOpen` 的 seize 分支确实被走到（那时 owner 必然非零）。
2. **进度探针**（父类 start 会把进度写进对象本身）：
   ```
   DAGU-DISPLAY P3: base start progress %u -> %u (passed open gate=%u) modeCount=%u flag6298=%u
   ```
   - `this+6288`（`0x7873ec` `str w8,[x9,#6288]`，`x9=[sp,#104]=this`）：open 门闸之后立刻自增，
     **前后不同 ⇒ 门闸通过**；
   - `this+6088`（`0x787434`）：`0x78742c` 调用的返回值（<16 会走 0x7474 分支）；
   - `this+6298`（`0x787418`）：`0x7873f8` 调用的布尔结果。

   三个字段全在基类实例（0x18a0）之内：0x1890 / 0x17C8 / 0x189A。

### 14.5 判读

| `progress` | 结论 |
|---|---|
| `0 -> 0`（未通过门闸）且 3 次 dirty `open` 全成功 | `open` 的结果与 options 无关，失败发生在**门闸之后但没到 6288 自增**——即 `blr` 返回后 `tbnz` 判的就是 false，需要再看 `w0` 是不是被日志残值影响（下一步把 `w0` 也从 `start` 前/后读出来） |
| `0 -> 1`（通过门闸） | 失败在 0x73a0 之后的内部检查；用 `modeCount`/`flag6298` 定位到具体那一步 |
| dirty `open` 有失败 | 脏 options 确实被带进 `handleOpen` 的 seize 分支，与 §14.3 的源码结论冲突，需重新核对 `__owner` |

### 14.6 构建结果（门闸指令 + 复现/进度探针镜像）

```
KERNEL_RC=0  BOOT_RC=0  （Undefined symbols / duplicate symbol 均为 0）
kernel/kernel.macho  ecd2c704d0e42c4555d732f3625ce939d8e0c63b269ff9f59cd608afd385e635
boot/boot.img        cf2863262c8af1db9f0407dd523bb2db31c45aff7173b03fafef5ae9c361b2ad
```

---

## 15. mode 表为什么是空的：`PE_i_can_has_debugger` 门闸（本轮，只分析）

### 15.1 关键指令（`IOMobileFramebufferLegacy::start`，open 门闸之后）

```
0x7873d8: f94037e9  ldr   x9, [sp, #104]      ; x9 = this
0x7873dc: b0…       adrp  x10, <global>
0x7873e0: b940…     ldr   w8, [x10, #2424]    ; 全局计数
0x7873e4: 11000508  add   w8, w8, #1
0x7873e8: b900…     str   w8, [x10, #2424]
0x7873ec: b91893…   str   w8, [x9, #6288]     ; this+6288 = 进度（我们看到的 progress）
0x7873f8: d2800000  mov   x0, #0              ; 参数 NULL
0x7873fc: 94006cef  bl    #111548            ; == PE_i_can_has_debugger(NULL)
0x787404: 7100001f  subs  w9, w0, #0
0x787408: 1a9f07ea  cset  w10, ne             ; w10 = (ret != 0)
0x787418: 3901850a  strb  w10, [x8, #6298]    ; this+6298 = flag6298
0x787420: 39400108  ldrb  w8, [x8]
0x787424: 36001148  tbz   w8, #0, #552        ; flag==0 -> 0x78754c（跳过 mode 表）
0x78742c: 97ffe49a  bl    #-48536            ; -> 0xfffffff00577b694（族内）
0x787430: f94037e8  ldr   x8, [sp, #104]
0x787434: b9180500  str   w0, [x8, #6088]     ; this+6088 = modeCount
```

veneers（`adrp x16 ; ldr x16 ; br x16`）解析：

| veneer | 目标 | 符号 |
|---|---|---|
| `0x57a26f8` | `0xfffffff00bec410c` | `_IOLog` |
| `0x57a27b8` | `0xfffffff00bf80ac8` | **`_PE_i_can_has_debugger`** |
| `0x57a2e6c` | `0xfffffff00c0779a0` | `___bzero`（清 mode 表） |

### 15.2 结论

1. **`modeCount` 不来自 provider 属性**。它是族自己的模式表条目数，由 `0x78742c` 那次族内调用返回后写进
   `this+6088`（`0x787434`）。整条路径里没有 `getProperty`/`copyProperty`，也没有对 provider 的查询。
2. **"查不到"的判据**是 `0x7873fc` 的返回值 == 0，即 **`PE_i_can_has_debugger(NULL) == 0`**：
   `0x787408` 把它变成 `this+6298`，`0x787424` 的 `tbz` 在它为 0 时跳到 `0x78754c`，
   **整个 mode 表构建被跳过** ⇒ `this+6088` 保持 0，随后 `start` 失败。
3. `flag6298` 的语义就是 **`PE_i_can_has_debugger(NULL) != 0`**（"这个内核是否被配置为可调试"），
   与 provider 无关；真机 `flag6298=0` 说明当前内核里这个值为假。

`PE_i_can_has_debugger`（`pexpert/arm/pe_init.c:606-620`）直接返回全局 `debug_enabled`；
而 `debug_enabled` **只**由设备树属性 `/chosen/debug-enabled` 赋值（同文件 `:475-492`，
`SecureDTLookupEntry("/chosen")` + `SecureDTGetProperty(entry, "debug-enabled", …)` + `bcopy` 到
`debug_enabled`）。它是 `boolean_t`（u32）。

### 15.3 缺的就是它：`/chosen/debug-enabled`

- 键名：**`debug-enabled`**，位于 **`/chosen`**；类型：**u32/boolean（非 0 即真）**，长度 ≤4。
- dagu 现在没有：`out/dagu/ipados-17.7.11-21H461/dagu/device-tree/hardware.dtb` 里
  `strings | grep debug-enabled` = **0**；真机 `flag6298=0` 独立印证运行时值为假。
- 补的位置（**不是胶水**）：ADT 生成器支持板级声明
  `UniXNU/scripts/unixnu/devicetree.py:366-372`（`[adt.chosen]`，类型表见同文件 `:259`
  `PROPERTY_TYPES = ('string','strings','u32','u64','bytes')`），所以 dagu 只需在 `board.toml` 加：

  ```toml
  [adt.chosen.u32]
  "debug-enabled" = 1
  ```

  然后重建 `payload` + `bootimg`（ADT 是 payload 的一部分，改完必须重新出镜像）。

### 15.4 顺带记下的两个常量

- `this+6288`：族 start 的**进度计数**（全局计数 +1 后写入），真机 `0→1` 证明 open 门闸通过。
- `this+6088`：**模式表条目数**（`0x787434`），真机 0 证明 mode 表一条都没建。

---

## 16. `0x577b694` 的真身：它不是"建表"，是实例序号（本轮，只分析）

### 16.1 结论：`modeCount` 这个判读作废

`0xfffffff00577b694` 只有 4 条指令：

```
0x577b694: a9bf7bfd  stp  x29, x30, [sp, #-16]!
0x577b698: 910003fd  mov  x29, sp
0x577b69c: d0009da0  adrp x0, <…>
0x577b6a0: 9112a000  add  x0, x0, #1192      ; x0 = 0xfffffff006b314a8（族 __DATA，偏移 0x2de8）
0x577b6a4: 94009c39  bl   #159972            ; veneer 0x57a2788 -> _OSIncrementAtomic
0x577b6a8: a8c17bfd  ldp  x29, x30, [sp], #16
0x577b6ac: d65f03c0  ret
```

`_OSIncrementAtomic(&g)` **返回自增前的旧值**。所以 `0x787434 str w0,[x8,#6088]` 写进
`this+6088` 的是**这个显示对象的实例序号（0 起）**，不是"模式表条目数"。
`modeCount=0` = "第一个实例"，完全正常——上一轮"mode 表一条没建"的判读**作废**。

随后 `0x787438-0x787444`：

```
0x787438: b957c908  ldr  w8, [x8, #6088]   ; 序号
0x78743c: 7100411f  subs w8, w8, #16
0x787440: 1a9f37e8  cset w8, lo            ; 序号 < 16
0x787444: 36000088  tbnz w8, #0, #16       ; 成立 -> 0x787474（建表区）
```

序号 0 ⇒ **进入了建表路径**，没有跳过。

### 16.2 建表路径后续（0x787474 起）

- `0x787474-0x787544`：按序号索引一张**族内静态基址**的表（`adrp x10, … ; add x10, x10, #1064` /
  `#2240`，`0x408` = 模型记录步长，`0x4080` = 16 × 0x408），并用 `___bzero`（veneer `0x57a2e6c`）清零；
- `0x787548` 之后连调 `0x5770784` 六次（族内的记录填充助手）；
- `0x787610`：`bl 0xfffffff0057870b0`，然后 `b 0xfffffff005788104`（收尾）。
  `0x7870b0` 解析出来是**日志函数**（内部经 veneer `0x57a2f68 = _vsnprintf` 与
  `0x57a2704 = _IOLogv`），不返回判据值。

### 16.3 新发现（重要，影响后续设计）

**`IOMobileFramebufferLegacy::start` 从头到尾除 open 那一次外没有任何 `blr`**（已逐条扫过
`0x7872e8`–`0x7879e8` 共 0x700 字节）：它**不调 slot 288 `startHardware`**。
所以：

- 真机 `gop=0`（`native_legacy_gop_mapping_observed` 从未触发）**不代表映射失败**——
  我们的 `startHardware()` 根本没被调用；
- `startHardware()` 在真机上应由**平台子类**（AppleCLCD / AppleDisplayPipe 一类，本移植没有）
  调用，`IOMobileFramebufferLegacy::start` 自己不调用；
- 这与 `startDisplay()` 后面那段 `if(!bootMapping || !primary) pm_observed(NotReady)` 一致的
  观察也吻合：即使 base start 返回 true，`bootMapping/primary` 仍然是空的，因为没人调 `startHardware`。

### 16.4 下一轮要加的探针（已按 lead 要求设计，本轮不出镜像）

```
P3: fields 6080=0x%x 6088=%u 6096=0x%x ordinalGlobal=0x%x
P3: modeTable[0..3] = 0x%llx 0x%llx 0x%llx 0x%llx
```

- `this+6080` / `this+6096`：`0x7870b0` 与建表区前后读写的相邻字段；
- `0xfffffff006b314a8`：`OSIncrementAtomic` 的全局计数器，连续两次 start 可看出序号是否真的自增；
- 静态表首项（由 `0x787474` 的 `adrp/add` 基址 + 序号 × 0x408 算出）：判断记录是否被写入。

另外，**"谁的返回值让 start 变 0"仍未定位**：收尾前没有再写 `[x29,#-89]` 的指令被找到，
下一轮把这几个字段与 `[x29,#-89]` 的值一起打，或者把 `start` 的返回值与 `startDisplay` 的
各分支对齐再判断。

---

## 17. 回读参考实现 `LegacyDisplayProbe.cpp`（本轮，只读 + 对比）

文件：`refs/UniXNU-sheng/package/LegacyDisplayProbe.cpp`（740 行）。
行号均指该文件。

### 17.1 `native_legacy_display_probe()` 完整序（`:494-520`）

1. `:498` `if(native_legacy_stage) return;` —— 一次性守卫（防二次 postModLoad）。
2. `:499` `void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);`
3. `:501` `native_legacy_display_static_init(); native_gop_presenter_static_init();`
   （两个 `__asm__` 别名的 own initializer，和我们一样由 late staging 提出来的）
4. `:501` `native_legacy_meta_status = OSMetaClass::postModLoad(handle);`
5. `:503-506` `PE_current_console` 几何校验（32bpp/未旋转/≤16384/stride≥width*4）。
6. `:507-510` `native_legacy_display_allocate()`、`getMetaClass()->getClassSize()`、
   `metaCast("IOMobileFramebufferLegacy") && metaCast("IOMobileFramebuffer") && metaCast("IOService")`。
7. `:511` `display->init()`。
8. `:512-517` 读 `offline-legacy-phase`；`init` 成功且 phase∈{2,3,4} → 存进 `pendingLegacyDisplay` 并
   **直接 return（不 attach、不 start）**；否则 `:518` 立刻 `release()`。

我们（`package/DaguDisplayGlue.cpp`）的 P1/P3 段与它一致，只少了 presenter 的 static_init。

### 17.2 `native_legacy_display_late_probe()` 完整序（`:617-739`）

1. `:618` 起一个 `busyReport` 内核线程（IOKit busy 观测，与显示无关）。
2. `:620-641` 依次跑本板全部其它探测（aes/keystore/cpufreq/thermal/…/touch/wifi/audio/backlight/dpu）；
   **dagu 一个都不需要**。
3. `:642` 取 `pendingLegacyDisplay`，为空则退出。
4. `:643` **`OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface")`**。
5. `:646-655` 用 `IOString("IOCoreSurfaceRoot")`/`"IOSurfaceRoot"` 组 `IONameMatch` 字典，
   `IOService::waitForMatchingService(matching, 5 s)`，记录 `native_legacy_surface_found`。
6. `:656-660` `PE_current_console` 几何校验。
7. `:666-673` **建 nub**：`new IOService` → `IODeviceMemory::withRange(v_baseAddr, rowBytes*height)`
   → `setDeviceMemory(OSArray)` → `setName("NativeGOPFramebuffer")`。
8. `:683` `nub->attach(IOService::getResourceService())` → `nub->start(parent)`。
9. `:686-696` **phase==4 才做**：`IORegistryEntry::fromPath("/arm-io", gIODTPlane)`、
   `setProperty("device_type","display-subsystem")`、`setName("gop-display", gIODTPlane)`、
   `attachToParent(..., gIODTPlane)`，结果存 `dtAttached`。
10. `:697-703` phase==3 走 `native_gop_presenter_create()` 路线（不发布原版 backend）。
11. `:705-707` **其余阶段**（含 4，但见判据）：
    ```cpp
    native_legacy_probe_match = (phase != 4 || dtAttached) && display->probe(nub,&score) == display;
    if (native_legacy_probe_match) attached = display->attach(nub);
    if (attached) { started = display->start(nub); native_legacy_start_result = started; }
    ```
12. `:708-726` 成功后登记 `activeLegacyDisplay`、phase==4 时可选建 GPU hand-off presenter、
    发布 `display-scale/rotation`；`fb-gpu=1` 的 presenter 挂 `getResourceService()` 而**不是**显示节点。
13. `:730-736` 失败：`stop/detach`、从 `/arm-io` 摘除、`release`。

**`startHardware()`（slot 288）在全文件里没有显式调用**（grep 无命中）。
它由族自己的 `start` 通过 slot 288 调用——见 §17.5 的更正。

### 17.3 base `start()` 返 false 时它怎么办

不重试、不走替代路径：`:707` 记下 `started`，失败就落到 `:730-738` 的清理分支，
并由 `native_legacy_display_checkpoint()`（`:116-122`）打一行
`NativeLegacyDisplay: not published: stage %u meta %d init %u surface %d/%u probe %u start %u dt %u`。
即：**它也只打印，不做补救**。这行日志正是我们现在缺的诊断——`surface`/`dt` 两个字段我们压根没有。

### 17.4 `native_legacy_backend_guard` 在 sheng 里（`:485-492`）

```cpp
__attribute__((noreturn,noinline)) void native_legacy_backend_guard(unsigned slot,void *object,void *caller) {
    native_legacy_guard_slot=slot;native_legacy_guard_object=(uintptr_t)object;native_legacy_guard_caller=(uintptr_t)caller;
    panic("NativeLegacyDisplay: leaf=%u caller=%llx stage=%u PM=%u swap=%u/%u copy=%08x bytes=%llu retire=%u handoff=%u/%u", ...);
}
```

**也是 `panic`**，与我们一致；差别只是它先把 slot/object/caller 与一批计数器落到全局再 panic。
我们的 `panic(...)` 已经带了 slot/display/caller，不需要改。

### 17.5 更正 §16.3：族 start **确实**调用 slot 288

§16.3 说"整个 `start` 没有 `blr`"是**我扫的窗口太短**（只到 `0x7879e8`）。参考板自己的脚本
`refs/UniXNU-sheng/scripts/build-gop-legacy-display.py:184` 断言的正是这段：
`0xfffffff005787ef8` 处 `ldr x8,[x0] ; ldr x8,[x8,#2304] ; blr x8 ; tbnz w0,#0`，
其中 `2304 = 288*8` —— 即 `this->slot288(provider)`，注释就写着
"Original bool start_hardware() call and result check"。
所以 **`startHardware()` 由族自己的 `start` 调用**，不是平台子类；我们的 `gop=0`
说明执行在到达 `0x787ef8` 之前就返回了 false。

### 17.6 差异表（sheng vs 我们）

| # | 项 | sheng | dagu 现在 | 影响 |
|---|---|---|---|---|
| 1 | IOSurface 前置 | `:643` load kext + `:646-655` 等 `IOCoreSurfaceRoot`/`IOSurfaceRoot` 5 s | **完全没有** | 族 start 若要建默认面/发布 surface 相关属性，缺它就会失败 |
| 2 | `/arm-io` 挂载 | `:686-696` phase=4 挂 `device_type="display-subsystem"`、名字 `gop-display` | **完全没有**（我们 phase=4 却不挂） | 参考流程在 phase=4 时 `probe` 的前置是 `dtAttached` |
| 3 | probe 前置判据 | `:705` `(phase != 4 || dtAttached) && probe(...)` | 无条件 `probe/attach/start` | 我们跑了参考实现本来会拒绝的组合 |
| 4 | presenter 初始化 | `:501` 同时调 presenter 的 own initializer | 未调（未编 presenter） | 只有 fb-gpu 路线需要 |
| 5 | 其它探测 | `:620-641` 二十余个 sheng 板级探测 | 无 | 与显示无关，保持无 |
| 6 | 失败诊断 | `checkpoint()` 打 stage/meta/init/surface/probe/start/dt | 只打返回值 | 缺 `surface`/`dt` 两个阶段位 |
| 7 | guard | 记录 + `panic` | `panic` | 一致 |

我们做了而 sheng 没做的：`open()` 自试/复位、`isOpen/isInactive/owner` 探针、
`progress`（`this+6288`）与 `this+6088` 探针——这些是诊断手段，保留即可。

### 17.7 下一步只做这三条

1. **补 IOSurface 前置**：在 late probe 建 nub 之前 `OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface")`，
   并用 `IONameMatch` 等待 `IOCoreSurfaceRoot`/`IOSurfaceRoot`（5 s），把两个结果打印成
   `DAGU-DISPLAY P4: iosurface load=%d found=%u`。
2. **补 phase=4 的 `/arm-io` 挂载**，并把 `(phase != 4 || dtAttached)` 作为 `probe` 的前置判据
   （与 `:705` 一致），打印 `dtAttached`。
3. **沿用 sheng 的 checkpoint 思路**，在 start 失败时一次打印
   `stage/meta/init/surface/probe/start/dt`，把"停在哪一阶段"变成一行日志。

三条都不改判定逻辑，只是把参考实现里"启动前必须存在的东西"补齐；
做完之后如果 base start 仍返回 false，再回到反汇编，用 `0x787ef8` 之前的分支定位。

---

## 18. 按参考实现补齐前置（本轮出镜像）

真机证据：`P3: probe`/`attach` 发生在 `IOSurfaceRoot::installMemoryRegions()` **之前 14 ms**，
即我们在 surface root 就绪前就建了显示对象。照 `LegacyDisplayProbe.cpp` 的顺序补齐：

### 18.1 改动（只动 `package/DaguDisplayGlue.cpp`）

1. **IOSurface 前置 + 等待**（对应参考 `:643-655`）
   - `OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface")`；
   - `IONameMatch = ["IOCoreSurfaceRoot","IOSurfaceRoot"]` 字典；
   - 以 100 ms 为一轮、最多 50 轮（5 s）轮询 `IOService::copyMatchingService(matching)`；
   - 日志：`DAGU-DISPLAY P4: iosurface load=0x%x rounds=%u waited_ms=%llu found=%u root=%p`。
     若 `found=0`，这行就是"sheng 的 5 秒等不到"的直接证据，`rounds=50` 即超时。
2. **phase=4 的 `/arm-io` 挂载 + probe 前置**（对应参考 `:686-696`、`:705`）
   - `IORegistryEntry::fromPath("/arm-io", gIODTPlane)` → `setProperty("device_type","display-subsystem")`
     → `setName("gop-display", gIODTPlane)` → `attachToParent(arm, gIODTPlane)`；
   - 日志：`DAGU-DISPLAY P4: dt attached=%u (phase=%u)`；
   - `probe` 前置改成 `(phase != 4 || dtAttached)`，与参考一字不差；
   - 不满足则 `P3: probe refused the node; nothing attached`（不再硬上）。
3. **失败 checkpoint**（对应参考 `:116-122`）
   - `DAGU-DISPLAY P4: not published: stage=%u meta=0 init=1 surface=%u probe=%u start=%u dt=%u`；
   - `stage=10` 表示已发布，`5` 表示走到 start 但被拒；`meta` 恒为 0（我们注册成功才会走到这里）。

其余诊断（open 自试、`progress`、`ordinal`）保留，但收敛成两行：
`before start isOpen/isInactive/owner` 与 `base start progress a -> b (passed open gate) ordinal`。

### 18.2 本轮日志的判读

| 现象 | 结论 |
|---|---|
| `found=1` 且 `dt attached=1` 且 `start=1` | 前置补齐即解决，进入 P4（`/arm-io` 已挂，接下来是 refresh/vsync） |
| `found=1`、`dt attached=1`、`start=0`，`progress 0 -> 0` | 失败仍在 base start 的 open 之前/之中，需要回到 `0x787ef8` 之前的分支 |
| `found=1`、`dt attached=1`、`start=0`，`progress 0 -> 1` | 过了 open 门闸，卡在建表之后的某步（用 `ordinal` 与静态表探针继续） |
| `found=0`（`rounds=50`） | dagu 上 5 秒内没有 `IOCoreSurfaceRoot/IOSurfaceRoot`，那是另一个问题（kext 装载或 prelink 角色） |
| `dt attached=0` | `/arm-io` 在 dagu 上不存在（dagu DTS 只有内存节点），则 phase=4 的 DT 路线不成立，需退回 phase=3 语义 |

### 18.3 构建结果

```
KERNEL_RC=0  BOOT_RC=0  （Undefined symbols / duplicate symbol 均为 0）
kernel/kernel.macho  adb9aca87cdd38aee28f82e6941d486e10013619746b1aa5dfeecb396adb2dfa
boot/boot.img        2c34ccc03a461e21fb9aaeab29f7c4def2650b8a41c6fb349926fd93cbba6450
```

---

## 19. P5：CPU 呈现链（本轮）

### 19.1 改动

1. **presenter 进 archive + 初始化**（差异表第④项）
   - `board.toml` 的 archives 条目改为 `"build-gop-display-dagu.py --with-presenter"`，
     `[kernel.embedded_components] GopFramebuffer` 同步改成同一字符串——`kernel.py:125` 要求
     "该命令在 archives 里恰好出现一次"，两处必须逐字相同，否则硬报错；
   - glue 里加 `__asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp")` 别名，并在 probe 中与显示类的
     initializer 一起调用（对齐 `LegacyDisplayProbe.cpp:501`）；
   - start 成功后：`native_gop_presenter_create()` → `native_gop_presenter_set_source(presenter, nub)`
     → `attach(IOresourceService)` → `start(home)`，打印
     `DAGU-DISPLAY P5: presenter=%p attached=%u started=%u`。
2. **CPU 呈现开关**：`offline-legacy-transfer=1`、`offline-legacy-cpu-present=1`、`offline-legacy-retire=1`。
3. **P5 观测**（每条最多 8 行）：
   - `native_legacy_prepare_scanout` 由 `false` 改成 **`true`**。这是硬阻塞：组件在
     `NativeLegacyDisplay.cpp:628/662/719/737` 用它作前置，返回 false 时直接
     `native_legacy_transfer_observed(kIOReturnNotReady,…)` 并放弃这一帧。参考实现里
     `boot_progress_prepare_scanout` 不存在时也返回 true（`LegacyDisplayProbe.cpp:103`）。
   - `transfer` / `copy` / `retire` / `frame` / `validate` 五个 observer 各打一行，带参数。

### 19.2 判据与已知的下一个阻塞

- 若出现 `P5: validate=1 accepted=1` → 帧开始进校验；随后应看到
  `P5: prepare_scanout`、`P5: copy`、`P5: frame`、`P5: retire`，屏幕应变画面。
- 若出现 `P5: validate … accepted=0 reason=<n>` → **面描述符是空的**：我们的
  `native_legacy_surface_width/height/stride/allocation/format/planes` 全部返回 0、
  `native_legacy_surface_descriptor` 返回 nullptr，校验器必然拒绝。
  参考板把这 7 个函数用 `.set` 绑到原始 IOSurface getter 上
  （`build-gop-legacy-display.py:145-155`，地址 `0xfffffff004b9ea…`/`0xfffffff004b9eb…`，是本板内核里的 IOSurface 代码）；
  **dagu 必须在自己的 IOSurface extent 里按内容找出这 7 条 getter**（形如 `ldr w0,[x0,#128]` 的 4 指令叶子），
  这是下一轮的首要任务。
- 若连 `P5: validate` 都没有 → 说明用户态客户端没有发起 swap（SpringBoard `sig=5` 仍在崩，
  没有内容可显示）；那时要报告的是"谁该触发 swap"，而不是继续改内核。

### 19.3 本轮新增/保留的日志一览

```
DAGU-DISPLAY P5: presenter=… attached=… started=…
DAGU-DISPLAY P5: prepare_scanout call=1 -> true
DAGU-DISPLAY P5: validate=1 accepted=? reason=… request=… surface=…
DAGU-DISPLAY P5: transfer=1 status=0x… bytes=… request=…
DAGU-DISPLAY P5: copy=1 ticks=… bytes=…
DAGU-DISPLAY P5: frame=1 kind=… lit=… box=…
DAGU-DISPLAY P5: retire=1
```

### 19.4 构建结果

```
KERNEL_RC=0  BOOT_RC=0  （Undefined symbols / duplicate symbol 均为 0）
kernel_args 含 offline-legacy-gop/transfer/cpu-present/retire
kernel/kernel.macho  8a87ab51add2bc2134a0aa5b15515aaa5517bc6f489ce5dcfefb1f099de20b2f
boot/boot.img        719c1af19ddc8c39b40c096f74a7b76caf0dc21522d6c35acebd9868b10ddd56
```

---

## 20. `DAGU-EXIT`：谁终结了进程（同一补丁内扩展）

`dagu-sig-trace.patch` 的 `kern_exit.c` 段扩展（仍是同一个补丁，未新开）：

```c
if (WIFSIGNALED(rv)) {
    static unsigned dagu_exit_reported;
    dagu_sig_dump(p);
    if (dagu_exit_reported < 10) {
        dagu_exit_reported++;
        printf("DAGU-EXIT: pid=%d comm=%s rv=0x%x sig=%d caller=%p\n",
            proc_getpid(p), p->p_comm, rv, WTERMSIG(rv), __builtin_return_address(0));
    }
}
```

注释里写明：SpringBoard 的 SIGTRAP 从不进 `psignal_internal`，所以终止状态是调用者直接设的；
RELEASE 下此处 x30 仍活着，`__builtin_return_address(0)` 就是返回地址。

### 20.1 预先算好的符号化表（本轮 kernel.macho）

`_exit_with_reason = 0xfffffff00bd0a6a0`，整个内核只有 **3 个 BL 调用点**：

| 调用点 | 返回地址 | 所在函数 |
|---|---|---|
| `0xfffffff00bd25804` | `0xfffffff00bd25808` | **`_postsig_locked` + 0x364** ← 致命信号的正规路径 |
| `0xfffffff00bd35294` | `0xfffffff00bd35298` | `_jetsam_on_ledger_cpulimit_exceeded` + 0xb4 |
| `0xfffffff00bd363a4` | `0xfffffff00bd363a8` | `_memorystatus_do_kill` + 0x22c |

`exit1_internal` 是 `return exit_with_reason(...)`，实际编译成 **尾转移（b）**，因此它不会出现在上表里：
若真机打出的 `caller` 不是这三个之一，就是"经 `exit1_internal` 尾调用退出"，
`caller` 会是 `exit1_internal` 的调用者（exit(2) 或 `thread_terminate` 路径）。

### 20.2 判读

- `caller=0xfffffff00bd25808` ⇒ SIGTRAP 是经由 `postsig_locked`（信号投递后的退出）走的，
  说明发信号的一侧没走 `psignal_internal` 的记录分支（例如 `sigsendsig` 直接构造 sigacts 路径，
  或我们记录的位置在它之后），下一步查 `postsig_locked` 的 sigacts 来源。
- `caller` 属于 jetsam/memorystatus 两个 ⇒ 被内存压力杀掉（但那样 sig 通常不是 5）。
- 其它值 ⇒ 尾调用自退，用同一个 `nm` 查即可定位。

### 20.3 构建结果（含 DAGU-EXIT）

```
KERNEL_RC=0  BOOT_RC=0  （Undefined symbols / duplicate symbol 均为 0）
kernel/kernel.macho  10a745018f099634edc4d1b25636f216b47718a775a1615b436cb494c5512387
boot/boot.img        c5e04d7cccc0cfbf9fa5102f5dc8a5c0a57a2489fb4f314dc99ff4feff2f1ae1
```

### 20.4 异常层记录（同一补丁内再扩展）+ EXC 判读表

补丁新增第三段 `osfmk/kern/exception.c`：`bsd_exception()` 入口把
`{task, exception, code[0], code[1], codeCnt}` 写进 `dagu_exc_ring[16]`（序号最后写、无 printf、无分配），
`exit_with_reason()` 侧调用 `dagu_exc_dump(proc_task(p), pid, p_comm)` 打印该 task 的条目：

```
DAGU-EXC: target=SpringBoard(27) exc=0x6 code=0x…,0x… cnt=2
```

`EXC_*` 常量取自 `osfmk/mach/exception_types.h`（xnu-b7545ced）：

| 值 | 名称 | 含义 / 与本问题的关系 |
|---|---|---|
| 1 | `EXC_BAD_ACCESS` | 访存错误；通常转 SIGBUS/SIGSEGV，**不会**是 sig=5 |
| 2 | `EXC_BAD_INSTRUCTION` | 非法指令；常转 SIGILL |
| 5 | `EXC_SOFTWARE` | 软件抛出（含 `__builtin_trap` 一类）→ 可转 SIGTRAP |
| **6** | **`EXC_BREAKPOINT`** | 断点/跟踪类 → **转 SIGTRAP(5)**，与观察一致；若真机 exc=6，说明是 Mach 异常层的断点，而 `sleh_synchronous` 环没记到 ⇒ 不是用户态 BRK 指令直接触发的那条路 |
| 10 | `EXC_CRASH` | 已转换的崩溃载荷（crash report 用） |
| 11 | `EXC_RESOURCE` | 资源限额（CPU/内存/wakeups）→ 平台策略杀，与 jetsam 同类 |
| **12** | **`EXC_GUARD`** | guarded 资源违规（注意：**12 不是 13**，13 是 `EXC_CORPSE_NOTIFY`）；`exception.c:873` 对非 developer mode 的 fatal EXC_GUARD 有专门处理 |
| 13 | `EXC_CORPSE_NOTIFY` | 已退出到 corpse 状态的通知，非致命源 |

判读：`exc=0x6` ⇒ 断点类异常经 Mach 层投递（查谁 raise：`ptrace`/调试器/内核注入）；
`exc=0xb` ⇒ 资源限额（与 jetsam 同类，查平台策略）；`exc=0xc` ⇒ guard 违规（框架断言）；
`exc=0xa` ⇒ 已是崩溃载荷。

### 20.5 构建结果（含 DAGU-EXC）

```
KERNEL_RC=0  BOOT_RC=0  （failed hunk / Undefined symbols / duplicate symbol 均为 0）
kernel/kernel.macho  822ea15a9de3c2745b15d10307192e32b69eed78f9b8ef4d60b9b3b1744286a0
boot/boot.img        48b3cc3c53c5eed17d2c0a18cb6af1c014494feadc6ec1c946c0d65a0725acf5
```

---

## 21. SIGTRAP 的真身：`ux_handler` × `EXC_BREAKPOINT`（本轮，纯分析）

### 21.1 符号化（镜像 `63cf5689…`）

```
$ python3 /tmp/symbolize_caller.py
0xfffffff00bdb24c0 -> _handle_ux_exception + 0x10c
_threadsignal: 0xfffffff00bd23d78
_postsig_locked: 0xfffffff00bd256a8
_kill: 0xfffffff00bd230ec
_ptrace: 0xfffffff00bd48ebc
```

`0xfffffff00bdb24c0` 正是 `bsd/uxkern/ux_exception.c:180` 那条调用的返回地址。

### 21.2 完整链路

```
Mach 异常（无 task/thread exception port 接管）
  -> exception_triage 交给默认 ux_handler 端口
  -> osfmk/kern/ux_handler.c:150  catch_mach_exception_raise()
  -> bsd/uxkern/ux_exception.c:114 handle_ux_exception()
     :128  ux_signal = ux_exception(exception, code, subcode)
     :103-104  case EXC_BREAKPOINT: return SIGTRAP;      <-- 就是这里
     :176  if (ux_signal != 0)
     :180  threadsignal(thread, ux_signal, code, TRUE)   <-- tag=1 的来源
  -> 待决信号 -> postsig_locked(tag=3) -> exit_with_reason
```

这也解释了前两轮的空白：

- `DAGU-SIG`=0：`threadsignal()` 不走 `psignal_internal()`；
- `DAGU-EXC`=0：`exception_triage` 走的是 **ux_handler 的 MIG 服务**（`catch_mach_exception_raise`），
  不是 `bsd_exception()`；
- `DAGU-EXIT` 的 caller 恒为 `postsig_locked`：它只是取走这条已被 `threadsignal` 置位的致命信号。

### 21.3 触发条件

`handle_ux_exception()` 在 `proc_findthread(thread)` 非空（该线程属于某个 BSD 进程）且
`ux_exception()` 返回非 0 时，用 `threadsignal()` 投递；对我们而言是
**`exception == EXC_BREAKPOINT` 且没有别的异常端口先接走它**。
发送者是内核的 ux_handler 线程（`current_proc()` 为 NULL），所以第 2 步要求的
`sender=<pid>` 只会打出 `(kernel)`——本轮**没有**再改补丁出镜像。

### 21.4 下一步（若要继续）

`EXC_BREAKPOINT` 在 arm64 上要么来自硬件 `BRK`（会先过 `sleh_synchronous`，而那是空的），
要么由内核/其它进程**合成**投递（调试器 `ptrace`、`thread_tell_debug`、看门狗类策略）。
下一轮应把 `mach_exception_raise`/`exception_triage` 里 `EXC_BREAKPOINT` 的投递方一并记录，
或在 ux_handler 侧记录 `code[0]`（`EXC_ARM_BREAKPOINT` vs `EXC_ARM_DA_DEBUG`）以区分"谁要求断点"。

---

## 22. DAGU-BRK：用户态 BRK 的 pc/lr（本轮）

### 22.1 取 pc 的位置与方式（源码确认）

- `osfmk/kern/ux_handler.c:150 catch_mach_exception_raise()` 只把 `code[0]`/`code[1]` 传给
  `handle_ux_exception()`，**自己不读线程状态**（`:128-151`）；
- `bsd/uxkern/ux_exception.c:114 handle_ux_exception(thread_t thread, int exception, code, subcode)`
  手里有目标 `thread_t`，在 `:180 threadsignal(...)` 之前插入记录即可；
- 读保存态**不走 `thread_get_state`**（避免拿锁/在异常路径重入），而是
  `struct arm_saved_state *ss = get_user_regs(thread);` 再用
  `get_saved_state_pc(ss)` / `get_saved_state_lr(ss)`（`osfmk/mach/arm/thread_status.h:549/651`），
  与 `osfmk/arm64/sleh.c:518` 用法一致。两个头（`<mach/arm/_structs.h>`、`<mach/arm/thread_status.h>`）
  必须放在文件自己的 include 之后，否则 `uint32_t` 未定义。

### 22.2 记录与输出

`osfmk/kern/exception.c` 新增 `dagu_brk_ring[16]`（pid/comm/exception/code/subcode/pc/lr/seq，序号最后写），
`exit_with_reason()` 按 pid 打印最多 4 行：

```
DAGU-BRK: pid=27 comm=SpringBoard exc=0x6 code0=0x… pc=0x… lr=0x… seq=…
```

`seq` 是该环的**总计数**，可用于判断 BRK 是否被重复投递。

### 22.3 关于 `DAGU-TRAP2`（本轮未做）

trap 环由 `patches/xnu/experimental/dagu-trap-commit.patch` 定义，并且那条链在 series 里**排在本补丁之后**；
本补丁既不能引用后定义的 static 符号，也不该去改它。要加"总计数器 + 无条件打印最新一条"，
应直接改 `experimental/dagu-trap-commit.patch`（一行计数 + 一行 exit 打印），下一轮可做。
本轮用 `DAGU-BRK.seq` 作为对照计数。

### 22.4 构建结果（DAGU-BRK）

```
KERNEL_RC=0  BOOT_RC=0  （error: 计数 0）
kernel/kernel.macho  0477ea98bbb30571312f68bb447b37a93dba19942542db56d7b01d4403ffd96c
boot/boot.img        60f318be425bcd76bf71d1848d924a213ee409f5693253e5995ae591df7b094f
```

---

## 23. 用户态 pc `0x1a2f4c744` 的离线符号化（本轮，未完成）

### 23.1 已确认

- 共享缓存位置：`044-76034-038.dmg`（SystemCryptex 卷）
  `/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64` + 52 个 `.NN` 子缓存
  （`hdiutil attach -readonly -nobrowse` 后可直接读）。
- 解析 61 个子缓存的 mapping 表（`dyld_cache_header` 偏移 `0x10` 起，每项 32 字节）：
  **缓存 VA 覆盖 `0x180000000`..`0x24c5ec000`**，`0x1a2f4c744` 落在这个区间内 ⇒
  该 pc 确实在共享缓存里，不是文件镜像。
- `dyld_info -shared_region` 不接受缓存文件（`file does not start with MH_MAGIC_64`），
  主缓存头的 `imagesCount` 在本版布局里读出来是 0（split-cache 的镜像表不在 `0x18`），
  所以"按镜像表查库名"这条路本机没走通。

### 23.2 未完成的一步：slide

slide=0 时读 `0x1a2f4c744` 得到的是数据字（`0x102b4, 0x20102bc, …`），不是代码 ⇒ **运行时 slide ≠ 0**。
用"该地址处必须是一条 `BRK`"作约束扫描 `0..0x60000000`（步长 `0x4000`），得到 **46 个候选 slide**，
每个候选处都是 `0xd4200020` = **`brk #1`**（个别是 `brk #0` / `brk #0xc471`）。

结论（不含库名）：

- 崩溃指令是 **`brk #1`**，即 arm64 上 `__builtin_trap()` / `os_crash()` / `__assert_rtn()` 的落点，
  属"主动断言"，与 `EXC_BREAKPOINT/code=1` 一致；`pc == lr` 说明就是该指令自身触发。
- 46 个候选无法靠字节唯一确定 slide，需要**一个已知的缓存内运行期地址**做锚点。

### 23.3 拿到 slide 的两个办法（下一步）

1. 内核侧一行打印：`shared_region` / dyld 缓存基址（我们 `log=1` 的持久日志能拿到），
   或让用户态 `dyld` 打 `_dyld_get_shared_cache_range()`。
2. 任意一份 `.ips`/crash 报告里都会写 `"sharedCache": {"base":…}` 与库名——最省事。

有了 slide：`cache_va = pc - slide` → 子缓存文件偏移 → 向前找 `MH_MAGIC_64` 得镜像 `LC_ID_DYLIB`，
即可给出"库名 + 偏移"并按同样的方式反汇编前后指令。

### 23.4 用 H9 数据点标定：数据点不可用（已验伪）

在主缓存 `dyld_shared_cache_arm64` 的**镜像表**里按路径串定位到 H9 条目
（`pathFileOffset=0x3b72d`，结构体 `{uint64 address, modtime, inode, uint32 pathOff, pad}`）：

```
H9.videoencoder image_info.address = 0x1b63f1000
```

而按老记录反推的运行期基址 = `0x1b642f2ec − 0x3e2ec` = **`0x1b63f1000`** ⇒ `slide = 0`。

**自校验通过但结论矛盾**：

- 读 `0x1b63f1000` 得到 `cf fa ed fe 0c 00 00 01 …`（MH_MAGIC_64）⇒ VA→文件偏移的映射方法正确、
  且 H9 确实在共享缓存里；
- 但读 `slide=0` 时的目标地址 `0x1a2f4c744` 得到的是数据（`4c 04 01 00 6c 04 01 04 48 06 01 00 …`），
  而且在 **±0x2000 内没有任何 BRK**。

⇒ 这条老数据点**不能用于标定本机**：要么那次崩溃发生在另一台/另一次引导（缓存带 ASLR slide），
要么当时是把地址按"文件镜像"而不是"缓存 VA"反算的。`slide=0` 与真机 BRK 事实不相容。

### 23.5 现状与下一步

- 已确证：崩溃指令是 `brk #1`（**7 次同址**、`pc==lr`）；
- 未确证：库名。滑动量需要**一个运行期锚点**：
  1. 任一份 `.ips` 的 `sharedCache.base`（最省事）；
  2. 或内核/`dyld` 打一行 `_dyld_get_shared_cache_range()`；
- 有锚点后：`cache_va = pc − slide` → 子缓存文件偏移 → 向前找 `MH_MAGIC_64` 读 `LC_ID_DYLIB`
  （本轮已验证这套映射在 H9 上正确：`0x1b63f1000` 处正是 Mach-O 头）。

---

## 24. shared region 的 base/slide：源码位置与本轮结果

### 24.1 源码事实（`out/feeds/xnu-b7545ced`）

| 内容 | 位置 |
|---|---|
| `struct vm_shared_region` 定义，含 **`uint32_t sr_slide`**、**`mach_vm_offset_t sr_base_address`**、`sr_size`、`sr_first_mapping` | `osfmk/vm/vm_shared_region.h:238-248` |
| `vm_shared_region_t vm_shared_region_get(struct task *)`（取引用，需 `vm_shared_region_deallocate`） | `osfmk/vm/vm_shared_region.h:321` |
| `kern_return_t vm_shared_region_start_address(sr, mach_vm_offset_t *, task_t)`（返回滑动后的起始地址） | `osfmk/vm/vm_shared_region.h:345` |
| `shared_region_map_and_slide_setup()`（建立时算 slide） | `bsd/vm/vm_unix.c:2235` / 调用点 `:2740` |

### 24.2 本轮未完成的原因

把 `vm_shared_region_get(proc_task(p))` 放进 `bsd/uxkern/ux_exception.c` 编译失败：
**`struct vm_shared_region` 在 bsd 视角是不完整类型**（字段定义在 `vm_shared_region.h` 的
`MACH_KERNEL_PRIVATE` 区段里），因此 `sr_base_address`/`sr_slide` 读不到
（`ux_exception.c:190-191: incomplete definition of type 'struct vm_shared_region'`）。
换成只看 `vm_shared_region_start_address()` 的写法仍需该结构的不完整指针即可，但同一段代码里
`dagu_brk_note` 的旧调用签名未同步，最后一版镜像没有产出。

**本轮没有新镜像**：磁盘上的 `kernel.macho` 仍是上一轮的 `0477ea98…`（DAGU-BRK 无 sr 字段），
boot.img 是各次失败尝试的产物，两者不配套，不要拿去刷。

### 24.3 下一步（一条明确动作）

把 shared region 的读取放到 **osfmk 侧**：在 `osfmk/vm/vm_shared_region.c` 里加一个导出函数

```c
void dagu_sr_range(struct task *task, uint64_t *base, uint64_t *slide);
```

（内部用 `vm_shared_region_get` + 读 `sr_base_address`/`sr_slide`，读完 deallocate），
再由 `bsd/uxkern/ux_exception.c` 只调用这个函数——bsd 侧不需要看到结构体定义。
随后 `DAGU-BRK` 打出 `srbase=0x… slide=0x…`，即可 `cache_va = pc − slide` 定位库名。

### 25.6 srbase 已进内核（本轮构建成功）

原型可见性确认：`osfmk/vm/vm_shared_region.h` 里 `#ifdef MACH_KERNEL_PRIVATE` 区段是 `:92-294`，
而 `vm_shared_region_get`（`:321`）、`vm_shared_region_deallocate`（`:325`）、
`vm_shared_region_start_address`（`:341`）都在**区段之外** ⇒ bsd 可直接调用，无需碰结构体字段。

因此 `handle_ux_exception()` 里改为：

```c
struct task *dagu_task = proc_task(p);
struct vm_shared_region *dagu_sr = dagu_task ? vm_shared_region_get(dagu_task) : NULL;
uint64_t dagu_srbase = 0;
if (dagu_sr) {
    mach_vm_offset_t dagu_start = 0;
    if (vm_shared_region_start_address(dagu_sr, &dagu_start, dagu_task) == KERN_SUCCESS)
        dagu_srbase = (uint64_t)dagu_start;
    vm_shared_region_deallocate(dagu_sr);
}
```

`DAGU-BRK` 现在打 `… pc=0x… lr=0x… srbase=0x… seq=…`；
拿到 `srbase` 后 `slide = srbase − 0x180000000`。

**只删了 `tree/.cache/xnu-work`，没有动 `tree/build/verified-root-host/keys/`。**

### 25.7 离线交集：不收敛

`SpringBoard`（OS 卷 `System/Library/CoreServices/SpringBoard.app/SpringBoard`）只有 **4** 条
`LC_LOAD_DYLIB`，`mediaserverd`（`/usr/sbin/mediaserverd`）**14** 条；交集 3 条：
`Foundation`、`/usr/lib/libSystem.B.dylib`、`/usr/lib/libobjc.A.dylib`。
24 个候选库**没有一个**出现在交集里（缓存化后二进制的直接依赖被大幅裁剪），
所以这条路无法把 24 缩到 1，必须靠 `srbase`。

### 25.8 构建结果（含 srbase，可刷）

```
KERNEL_RC=0  BOOT_RC=0  （error 计数 0）
kernel/kernel.macho  19c6affa08b9f2340531746246ebea8d03997e82fec28d867013721f5e272c78
boot/boot.img        9a0fcd89054e9ad5b16643a7ac1be367b2f3c76b397499ad1b9d4388a1a25307
```

### 25.9 srbase 格式串修正（可刷）

上一轮只把 `sr_start` 放进了结构体与实参，**没改格式串**，于是实参多一个、`seq` 读错位
（真机 `seq=2182742016`，未打印 `srbase=`）。本轮修正：

```
DAGU-BRK: pid=%d comm=%s exc=0x%llx code0=0x%llx pc=0x%llx lr=0x%llx srbase=0x%llx seq=%u
```

8 个占位符对应 8 个实参（pid, comm, exception, code, pc, lr, sr_start, seq）。
内核内已验证：`strings kernel.macho | grep DAGU-BRK` 输出带 `srbase=0x%llx` 的那一行。

```
KERNEL_RC=0  BOOT_RC=0  error 0
kernel/kernel.macho  fabda219d64e94ae2119833445d3214903b5a6223971b8680e7b721a8d77e635
boot/boot.img        f9b26398118be987c38d646b9d76a9d4e3bdba1c5e756eace6e31ef20d5588e8
```

另记：两次崩溃 pc 不同（`0x1a2f4c744` → `0x1a1570744`）⇒ **共享缓存 slide 每次引导都变（ASLR）**，
任何地址都不能跨引导复用，必须用当期 `srbase` 现算 `slide = srbase − 0x180000000`。

### 26. 崩溃点定位完成：FrontBoardServices + 0xf744

当期数据（同一次引导）：`pc = 0x1afe74744`、`srbase = 0x190aa4000`

```
slide    = 0x190aa4000 − 0x180000000 = 0x10aa4000
cache_va = 0x1afe74744 − 0x10aa4000  = 0x19f3d0744
```
（注意：`0x19f3cf744` 少算了 0x1000；正确值是 `0x19f3d0744`，且该处确实是 BRK，反证 `srbase` 就是缓存基址。）

| 项 | 值 |
|---|---|
| 子缓存 | `dyld_shared_cache_arm64.09`，文件偏移 `0x62a0744` |
| 指令 | `0xd4200000` = **`brk #0`**，紧邻 `0x19f3d0748` 是 `brk #1` |
| 镜像 | **`/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices` + `0xf744`** |

附近指令（`0x19f3d0704..0x19f3d0760`）：

```
0x19f3d0710: adrp x0, ...          ; 取一个全局指针
0x19f3d0714: ldr  x0, [x0, #768]
0x19f3d0718: mov  w1, #16
0x19f3d071c: bl   #9469272         ; 调用（比较/查找）
0x19f3d0720: cbz  w0, #20          ; 结果为空则跳过
0x19f3d0724: mov  x0, x20
0x19f3d0728: mov  x1, x19
0x19f3d072c: mov  x2, x21
0x19f3d0730: bl   #444748
0x19f3d0734: mov  x0, x21
0x19f3d0738: bl   -> 0x19fcd82e8   (桩区，未落到镜像)
0x19f3d073c: bl   -> FrontBoardServices + 0xad740
0x19f3d0740: bl   -> 0x19fcd7f04   (桩区)
0x19f3d0744: brk  #0
0x19f3d0748: brk  #1
0x19f3d074c: cmp  x0, #3
0x19f3d0750: cset w0, lo
0x19f3d0754: ret
```

判读：`brk` 紧跟一串 `bl`（其中一条落在 FrontBoardServices 自身 `+0xad740`），是
"调用→失败→编译器 emit 的 trap" 的尾部；该窗口内**没有** `adr`/`adrp` 指向 C 字符串，
所以**拿不到断言原文**（`__assert_rtn` 那种会先把字符串地址装进 x0，这里没有）。
`brk #0` 与 `brk #1` 相邻，符合 `__builtin_trap()` / `os_crash()` 一类的落点特征。

结论：**SpringBoard 与 mediaserverd 的 `sig=5` 来自 FrontBoardServices 内部一处 trap（+0xf744）**，
不是内核注入、不是 jetsam、不是硬件断点。

### 26.1 `FrontBoardServices +0xf744` 周围调用解析（离线）

| 指令 | 目标 | 归属 |
|---|---|---|
| `0x19f3d071c bl` | `0x19fcd8474` | **stub island**（`adrp x16,page ; add x16,x16,#imm ; br x16`），不是 GOT 装载 |
| `0x19f3d0730 bl` | `0x19f43d07c` | `FrontBoardServices + 0x7c07c`（库内函数） |
| `0x19f3d0738 bl` | `0x19fcd82e8` | **stub island**；同款 `adrp/add/br`，其 adrp/add 目标 ≈ `0x1800edc88`（缓存首子缓存区） |
| `0x19f3d073c bl` | `0x19f46e740` | `FrontBoardServices + 0xad740`，而这里本身是 **objc_msgSend thunk**：`adrp x1; ldr x1,[sel]; adrp x16; ldr x16; br x16` |
| `0x19f3d0740 bl` | `0x19fcd7f04` | **stub island**（`adrp x16; add x16,x16,#0x888; br x16`） |

函数边界：崩溃点所在函数的**真实入口是 `0x19f3cf710`**（`stp d15,d14,[sp,#-160]!` … `sub sp,sp,#448`）。
它前面 `0x19f3cf6d0` 是紧邻的小 thunk：

```
ldr  x8,[global+3512] ; cmn x8,#1      ; x8 == -1 ?
b.ne +20                               ; 已初始化 -> 跳过
ldr  x0,[global+3504]                  ; x0 = 参数
b    <stub>                            ; 尾调用（初始化例程）
```

即典型的 **"缓存全局对象，未初始化则先初始化"**（dispatch_once / os_once 风格）。
把这两处放在一起看：`+0xf744` 的 trap 是**在一次 objc_msgSend 与两个桩调用之后**发生的，
符合"取某个 FrontBoardServices 服务对象 → 拿不到 → 编译器 trap"的形态；
但窗口内没有字符串地址装载，**无法给出断言原文**。

判读（保守）：这是 FrontBoardServices 内部的服务/对象懒初始化路径，在缺少对应
XPC/bootstrap 服务的移植环境下失败并触发 `__builtin_trap()` 一类的落点；
不是内核注入，也不是资源限制。

### 26.2 selector / 符号解析：本轮未成功（如实记录）

尝试与结果：

1. **函数体内可达字符串扫描**（`0x19f3cf710..0x19f3d0744`）：逐条跟踪 `adrp`→`add`→`ldr xN,[slot]`，
   把槽内容当作指针读字符串——**0 命中**。
   原因：这些槽（`__objc_selrefs`、`__got`）里存的是 **chained fixup 编码值**，不是明文指针；
   直接 `ldr` 得到的是带 next/target 位域的整数，解出来才是地址。
2. **两个桩**（`0x19fcd82e8`、`0x19fcd7f04`）位于 **stub island**，自身是 `adrp x16; add x16,x16,#imm; br x16`；
   其 `adrp+add` 目标（如 `0x1800edc88`）落回缓存首块区，但**该处同样是 fixup 重定向的跳板**，
   未解码前无法给出符号名。
3. `FBS +0xad740` 确认是 **objc_msgSend thunk**（`adrp x1; ldr x1,[sel]; adrp x16; ldr x16; br x16`），
   其 `sel` 槽同样是 chained fixup。

结论：**本轮没有拿到任何明文 selector / 符号名**，不编造。要拿到需要：

- 解析主缓存头 `LC_DYLD_CHAINED_FIXUPS`（`dyld_chained_fixups_header` → `imports` + `symbols` 池 +
  `starts_in_image`/`seg_info`），把 `DYLD_CHAINED_PTR_ARM64E` 的 `bind` 项解成符号名；
  这条对我们 `.09` 子缓存同样适用（fixups 在主缓存里，按子缓存索引）。
- 或者直接用崩溃现场的 `.ips`（有 backtrace 与符号化帧），成本更低。

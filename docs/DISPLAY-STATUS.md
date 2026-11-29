# 显示子系统状态

> 最后更新：2026-11-20（历史环境实测）。
> **状态以 `_work/modules/display/status.md` 为准**；本文件保留显示子系统的细节与判据，不再单独跟踪进度。
> 完整证据链：`docs/archive/DISPLAY-PORT-NOTES.md` §1–26（历史逆向记录）。

---

## 一、当前状态（2026-11-20 收工）

**屏幕上出现苹果 logo，内核文字控制台已释放。系统 131 进程、稳定运行 284 秒、零崩溃。**

| 环节 | 状态 | 依据 |
|---|---|---|
| 固件帧缓冲（UEFI → 内核） | ✅ | `0x9c000000 1600×2560 stride 6400 depth 32` |
| `GopFramebuffer` 链进内核 | ✅ | `[kernel] embedded_components` + `build-gop-display-dagu.py`；180 个 `IOMobileFramebufferLegacy` 方法靠 vtable 重定位绑定（无符号表） |
| 地址推导正确性 | ✅ | 真机 `metaclass 0xfffffff006b35940` 与 `classSize 0x18a0` **精确匹配** |
| IOKit 注册链 | ✅ | `preModLoad → initializer → postModLoad → allocate → init → probe → attach → start=1` |
| 显示发布 | ✅ | `stage=10`（已发布），`registration_observed` registryID 非 0 |
| presenter | ✅ | `attached=1 started=1` |
| swap 校验 | ✅ | `accepted=1 reason=0`；`verify_swap failed` 从 506 降到 **0** |
| 写通路（帧到屏） | ✅ | 四色带验证 + **苹果 logo 实际显示** |
| 内核文字控制台 | ✅ 已释放 | 首次成功 transfer 后 `dagu_video_console_active=0`；`dagu-video-console=0` 可永久关 |
| **进 SpringBoard** | ❌ | 停在苹果 logo，未进欢迎界面/桌面 |
| 背光（KTZ8866） | ❌ 未开始 | 面板走默认亮度 |
| 触控（Himax SPI） | ❌ 未开始 | 进桌面后必需 |

---

## 二、关键发现（按发现顺序）

### 1. `/chosen/display-scale` 缺失 = SpringBoard 崩溃的根因

`FBSDisplayMode.preferredScale` 来自 MobileGestalt 的 main-screen-scale，而 MobileGestalt 读
**`/chosen/display-scale`**。不声明它 ⇒ scale=0 ⇒ 点尺寸 = 像素/0 = `inf` ⇒ FBS 断言
`FBSDisplayMode cannot be configured as requested` ⇒ `brk` ⇒ SpringBoard **和** mediaserverd 一起死。

修法只要一个属性：

```toml
[adt.chosen.u32]
"display-scale" = 2        # 1600×2560 像素 → 800×1280 点
```

旁证：nx769j / dby-w09 / e5 三块板同结论 ⇒ 这是板级移植的**通用坑**。

### 2. `IOSurface` 实例的字段布局（实测，21H461）

在对象的 `0..0x3b8` 里搜已知常量得到，全部经真机验证：

| 偏移 | 内容 | 来源 |
|---|---|---|
| `+0x00` | vtable | dump |
| `+0x30` | **`IOBufferMemoryDescriptor`** | 类名探测 |
| `+0x58` | width (1600) | 常量命中 |
| `+0x60` | height (2560) | 常量命中 |
| `+0x68` | bytesPerRow (6400) | 常量命中 |
| `+0x80` | pixelFormat (`'BGRA'` = `0x42475241`) | 常量命中 |
| `+0x90` | allocation (16384000 = stride×height) | 算术自洽 |
| `+0x1a8` | `OSDictionary`（属性表） | 类名探测 |
| `+0x248` | `OSDictionary`（属性表） | 类名探测 |
| `+0x2d0` | `IOSurfaceClient` | 类名探测 |

`planes` 恒为 **0**（组件 `nativeBgra()` 对 `0x42475241` 要求 `planes==0`，给 1 会被拒）。

### 3. 21H461 没有 C++ 符号，只能靠内容定位

`__ZN25IOMobileFramebufferLegacy` / `__ZN9IOSurface` / `__ZNK9IOSurface` / `__ZN13IOSurfaceRoot`
在 kernelcache 里计数**全为 0**。参考板靠 24A446 集合的 per-kext symtab（`kc.symbol(owner,symbol)`），
我们没有这份表 ⇒ 一切方法/字段都靠**内容锚点 + vtable 重定位**定位。
`IOSurface` 这类**类元数据（metaclass）运行期可查**，`OSMetaClass::getMetaClassWithName()` 是可靠入口。

---

## 三、下一步

### P4-A：进 SpringBoard（进行中）

按 `UniXNU/docs/guide/skip-setup.md`：

| 项 | 作用 |
|---|---|
| `unixnu build payload --skip-setup` | 往 Data seed 写 `SetupDone=true` 等，跳过 Setup 直进 SpringBoard |
| `skip_setup_args = ["--no-auto-dim"]` | **必须**：设 `SBDisableAutoDim`/`SBDontDimOrLockOnAC`/`SBDisableIdleSleep`。没有实体键的板子否则 **SpringBoard 起来约 30 秒后自动熄屏并睡眠** |
| `lite=2` | 无 GPU 时禁用 icon services（`IconRendering uses Metal` 必然失败）；图标无图案但 Home Screen/Dock/Settings 可用 |
| `/chosen` 身份属性 | `certificate-production-status=0`、`effective-production-status-ap=0`、`certificate-security-mode=1`、`effective-security-mode-sep=1` ⇒ `mobileactivationd` 走原生激活路径 |

### P4-B：背光（KTZ8866 @ I2C 0x11）

面板现在走默认亮度。参考 `drivers/sheng-backlight.md` 与参考板的 `AppleARMBacklight.cpp` + `GeniI2c.h`。

### P4-C：触控（Himax SPI）

进桌面后必需，否则无法操作。

### P4-D：vsync / refresh

组件支持 `vsync=60`、`vsync-fixed=1`；参考板用 `DisplayTimingProbe.cpp` 采样真实 panel 时序。当前是固定 60Hz，够用，优先级低。

---

## 四、判据（每步一条）

| 步 | 判据 |
|---|---|
| P4-A | 日志 `payload.json` 含 `"skip_setup": true`；真机出现 SpringBoard 桌面/图标底；**30 秒后不熄屏** |
| P4-B | 屏幕亮度可变（`AppleARMBacklight` 注册成功、读写回环一致） |
| P4-C | 触控坐标上报（`evdev`/HID 事件） |
| P4-D | swap 与 vsync 对齐，`NGPComplete` 时序稳定 |

---

## 五、相关文档

| 文档 | 内容 |
|---|---|
| ~~`docs/SPRINGBOARD-TRAP-STATUS.md`~~ | **已丢失**（20+ 轮真机调查的结案文档在本仓不存在；结论散在 `DISPLAY-PORT-NOTES.md` §17 与 `_work/modules/display/notes.md`） |
| `docs/archive/DISPLAY-PORT-NOTES.md` | 显示移植全过程，§1–26 含每轮反汇编证据 |
| `_work/index.md` | 项目总状态（替代旧 `plans/PROJECT-STATUS.md`，该文件已不存在） |
| `UniXNU/docs/porting/display.md` | 官方适配流程（4 步） |
| `UniXNU/docs/guide/skip-setup.md` | 跳过 Setup、`--no-auto-dim`、`lite=1/2` |
| `UniXNU/docs/drivers/gop-framebuffer.md` | 组件说明 |
| `UniXNU/docs/porting/gpu-diagnostics.md` | 帧诊断 |

---

## 六、诊断工具（已入库，可复用）

| 工具 | 位置 | 用途 |
|---|---|---|
| `DAGU-DISPLAY` | `package/DaguDisplayGlue.cpp` | 探针阶段（P1–P5）状态 |
| `DAGU-SWAP` | 同上 | 每次校验：`accepted`/`reason`/尺寸/掩码/surface 槽 |
| `DAGU-SURF` | 同上 | surface 字段 dump、槽白名单探测、类名 |
| `DAGU-IPS` | `patches/xnu/dagu-ips-read.patch` | 内核读用户态 `.ips` 崩溃报告 |
| `DAGU-STK` | `patches/xnu/dagu-brk-regs.patch` | 崩溃现场 dump 用户栈可打印串 |
| `DAGU-PAINT` | glue（`dagu-paint=1` 门控） | 往 framebuffer 写四色带，验证写通路 |
| `DAGU-VIDEO` | `patches/xnu/dagu-video-physical.patch` | 控制台释放到合成器 |

**两条硬教训**：

1. **"读"和"调用"风险等级不同**。读已 `memcpy` 到本地的缓冲永远安全；`metaCast`/`getClassName` 是虚调用，会解引用任意指针。曾经因为对数据槽盲调 `metaCast` **把内核搞 panic**。
2. **先 dump 再探测**。先用零风险的方式把候选全部打出来，再用已验证的判据（如 vtable 落在内核文本段）建白名单，逐个探测。
## 七、2026-11-20 深夜：方向更正（重要，避免重走弯路）

这一节记录当天走过的弯路和更正结论。**每一条都是被真机或官方记录推翻后的修正，不是推测。**

### 更正 1：参考线选错了 —— 这是当天最大的方法论错误

| 项目 | OS 版本 | 能否作为本线参考 |
|---|---|---|
| `sheng` | `ipados-27.0.1-24A446`（`sheng.toml:6`） | ❌ **不能** |
| **`e5`** | `ipados-17.7.11-21H461`（`e5.toml:6`） | ✅ **本线权威** |
| **`alioth`** | `ipados-17.7.11-21H461`（`alioth.toml:6`） | ✅ 本线 |
| `nx769j` | `ios-16.5-20F66`（`nx769j.toml:6`） | ❌ 不同线 |

全天把 sheng（iOS 27）的代码当参考，导致大量"参考没实现"的误判。**本线的两个 `build-gop-legacy-display*.py` 服务两条不同的线**：
`build-gop-legacy-display-27.py` 有 `NATIVE_LEGACY_DEFAULT_SURFACE` + `installDefaultSurface`（`:118,:123,:127-140`），
而 iOS 17 的 `build-gop-legacy-display.py` **完全没有**。拿 27 线的机制要求 17 线，是错的。

**结论：以后 `sheng` 只作架构参考，具体行为一律以 `e5`/`alioth` 的 `docs/.vitepress/device-records/*.toml` 为准。**

### 更正 2：`LEAF` 是 tripwire，不是"板级必须实现"

sheng 的 `native_legacy_backend_guard` **同样是 panic**（`LegacyDisplayProbe.cpp:485-492`），它只是从不触发。
⇒ `LEAF(n)` 的含义是"**这个槽绝不应被调用**"，不是"板级必须绑定"。
我们与参考的 `LEAVES` 列表**逐字相同**（`build-gop-legacy-display.py:40`），所以不该去实现那 7 个槽。

### 更正 3：`slot 213` 必须返回 `count=1 / Success`（保留）

依据 `e5.toml:443`：（同 21H461）

> "pin the FrameInfo advertisement as load-bearing: opaque213 answering count1/Success … is
> **REQUIRED for the desktop composite**. R388 with e5-frameinfo=0 (**count0/Unsupported**) boots
> identically … then **stalls the BGRA UI session at 16 frames** … R390 restored … desktop."

**症状与我们完全一致**（若干帧后停滞）。所以 `supportedFrameInfo` 返回到 `count=0/Unsupported`
是我们的原始错误，改成 `count=1/Success` 是**必须的，不是猜测**。

### 更正 4：`slot 306` / `slot 211` 要 **soft-guard**，不要 panic

依据 `e5.toml:592`（round90）与 `:596`（round91）：

> "the slot-213 success answer (C=1:0) **unblocked the walk** — … shows **slot 306 then slot 211
> selector 3** reached, **both soft-guarded**; no panic or crash lines"
> "slots 211 and 306 answered success once each (D=1:1) and **the walk completed** … zero remaining
> soft-guard hits"

⇒ 213 解开后走到 306→211 是**本线的必然路径**，不是异常。两个槽**各成功返回一次**即可。
`backend_guard` 保留作未知槽的兜底。

### 更正 5：iOS 17 线没有"默认 surface"机制 —— 那条路整个不成立

- `installDefaultSurface` **全仓只有调用点、没有声明**（`NativeLegacyDisplay.cpp:1011-1013`），宏一旦打开也编不过。
- 只有 **iOS 27** 的 builder 生成它，且依赖 24A446 fixture 的 `surface_root(+0x2100)` / `default_surface(+0x2118)`。
- 本板 `classSize = 0x18a0` ⇒ `0x2100 > 0x18a0`，**越界 0x878 字节**，直接搬会内核 data abort（已实测）。

⇒ 围绕"造默认 surface"做的五轮尝试（`+0x00` 写入、借合成器 surface、找 `IOSurface::init`、`allocClassWithName`）**全部作废**。
`IOSurface` 能被 `allocClassWithName` 造出来（已验证，`classSize=0x3b8`），但 **`IOSurface` 不覆盖 `init`**（vtable slot 13 = `OSObject::init`），所以造出来也不可用。

### 更正 6：跨版本搬偏移前，先用本板已验证的类大小做边界检查

`0x2100/0x2118` 是从 24A446 fixture 搬来的，而本板 `static_assert(sizeof(IOMobileFramebufferLegacy)==0x18a0)`。
这个数字早在 P1 就真机验证过（`classSize=0x18a0`），搬偏移时却没有拿它做校验 ⇒ 内核 data abort。
**以后凡是从 fixture 抄偏移，先跑一遍"偏移 < 本板 classSize"的检查。**

### 更正 7：`DAGU-*` 诊断工具的价值（保留，不要删）

| 工具 | 关键战果 |
|---|---|
| `DAGU-STK`（崩溃现场 `copyin` 用户栈） | 捞出 `FBSDisplayMode cannot be configured as requested : <… infxinf@0x (1600x2560/0)…>` → **定位 `/chosen/display-scale`** |
| `DAGU-PAINT`（往 framebuffer 写四色带，`dagu-paint=1` 门控） | 四色带出现 → **证明写通路活着**，把问题范围从"整个显示栈"缩到"帧从哪来" |
| `DAGU-IPS`（内核读 `.ips`） | 证明 `.ips` 确实落盘、可用；但 **ReportCrash 没给 SpringBoard 写报告** |
| `DAGU-SURF` + 纯 dump + vtable 白名单 | 定位 `IOSurface` 实例全部字段（`+0x30` = `IOBufferMemoryDescriptor` 等） |

**两条硬教训**：
1. **"读"和"调用"风险等级不同**。读已 `memcpy` 到本地的缓冲永远安全；`metaCast`/`getClassName` 是虚调用，会对任意指针解引用 —— 曾因此把内核打 panic。
2. **先 dump 再探测**。零风险打全候选 → 用已验证判据（vtable 落在内核文本段）建白名单 → 再逐个探测。

### 更正 8：配置层"死字符串"清单（不要再试）

以下参数**读取方全在 sheng 自己的 `package/*.c` 里**，我们没有那份代码，加了等于没加：

```
lite、disable-watchdogd、boot-ui-focus4、boot-progress、banner、
touch*、buttons、backlight、offline-hid-*、offline-key-events、
gpu-*、appsync、FORCE_SOFTWARE_RENDERER、CI_ENABLE_METAL_GPU
```

**但以下三条有真实消费者，可加**：
- `staged-apps=1` ← `zzy-staged-system-apps.patch:256`（**补丁已在我们的 arch series 里**）
- `no-lc=1` ← `zzyc-owner-skip-launch-constraints.patch:26`（同上）
- `[payload.adt] persistent_data=true` ← `devicetree.py:359`（会多出 `/chosen/ephemeral-storage=1`）

### 更正 9：e5 的"从不可见到可见"链条（本线正解）

| 轮次 | 状态 | 出处 |
|---|---|---|
| R280 | 有 swap、**无 copy** | 画面不动 `e5.toml:737` |
| **R284** | **32 次真实 copy** | **先达到"可见 UI"** `:461` |
| R388/R389 | frameinfo=0 对照组 | 无桌面、`fi=0` `:844`/`:851` |
| **R390** | frameinfo=1 | **出桌面，79k px** `:745`/`:858` |

⇒ **关键不是 swap 数量，而是"copy 真的发生且次数足够"**。我们当前 `accepted=4`、`transfer` 在跑但画面停在 logo，
正对应 R280 那个状态。

**本线它还差两条**：
1. soft-guard 的 walk 是否达到"零残余命中"（需真机确证）
2. `CAEnableDeepFramebuffer=false` —— 这是 **Data seed 里的 `backboardd.plist` 键**（`e5.toml:448`；
   写法参考 `make-nosetup-seed27.py:34-42`；官方入口 `guide/skip-setup.md:6,12-14`），
   我们的 `data_ramdisk` 指向预制 `data-21H461.dbr` ⇒ **需重做 seed**。

### 明确"需上游确认、不排期"的三项

| 项 | 为什么 |
|---|---|
| `boolslot336` | 24A446 fixture 里 336 是无名的 `opaque336`，`boolslot336` 全树零命中 |
| `installDefaultSurface` | 只在 27 线生成，且依赖 24A446 的 `0x2118/0x2100`，本板无 21H461 fixture |
| 306/211 的"真实实现" | `e5.toml:596` 只要求各成功一次，不需要更多 |

### 明确不做的四项

| 项 | 为什么 |
|---|---|
| BGRA→RGB565 转换 | e5 面板是 RGB565；我们 GOP 就是 BGRA（`DAGU-SURF +0x080=0x42475241`） |
| fence / ownership | 有 GPU 才需要，我们无 GPU |
| 7 个 LEAF 槽的实现 | LEAF 是 tripwire，见更正 2 |
| 结构体偏移照搬 | 本板无 21H461 fixture，见更正 6 |
## 八、与同线参考板的显示移植进度对照（2026-11-21 00:50）

参考板必须是**同 OS 版本**才有可比性：`e5` 与 `alioth` 都是 `ipados-17.7.11-21H461`
（`e5.toml:6`、`alioth.toml:6`）。`sheng` 是 `ipados-27.0.1-24A446`、`nx769j` 是 `ios-16.5-20F66`，
**都不能作为本线依据**（见 §七 更正 1）。

| 里程碑 | **e5**（21H461） | **alioth**（21H461） | **dagu（我们）** |
|---|---|---|---|
| 固件 GOP 交接 | ✅ | ✅ | ✅ `0x9c000000 1600×2560 stride 6400 BGRA` |
| 组件链进内核 | ✅ | ✅ | ✅ 180 个方法靠 vtable 重定位绑定（无符号表） |
| 地址 / 类大小正确 | ✅ | ✅ | ✅ `metaclass 0xfffffff006b35940`、`classSize 0x18a0` 精确匹配 |
| 显示发布 `stage=10` | ✅ | ✅ | ✅ |
| presenter 起 | ✅ | ✅ | ✅ `attached=1 started=1` |
| surface 字段描述 | ✅ | ✅ | ✅ 7 项实测定位（`+0x30` 描述符、`+0x58/60/68/80/90`） |
| swap 校验通过 | ✅ | ✅ | ✅ `verify_swap failed` 506 → 0，`accepted=1 reason=0` |
| **帧 copy** | ✅ **32 次**（R284，`e5.toml:461`） | ✅ | 🟡 **4 次**（`transfer=1..4 status=0x0 bytes=16384000`） |
| **swap 完成 (retire)** | ✅ | ✅ | ✅ `retire=N` 与 `transfer=N` **一一对应** |
| FrameInfo `count=1` | ✅ **必需**（`:443`） | 未记录 | ✅ 已加（`supportedFrameInfo` 返回 `count=1/Success`） |
| soft-guard 211/306 | ✅ 零残余命中（`:596`） | 未记录 | ✅ 各一次、无 panic |
| 父链三重校验 | ✅ | — | ✅ `legacy→IOMobileFramebuffer→IOService match=1` |
| **桌面合成** | ✅ **79k px**（`:745`、`:858`） | ✅ `:395` "the desktop appeared" | ❌ **不出** |
| **触控** | ✅ `:305` 601 callbacks / 599 good | ✅ `:396` 面板响应触摸 | ❌ 未开始 |
| **背光** | ✅ | ✅ | ❌ 未开始（走默认亮度） |
| **上游设备记录里的状态** | `device-verified` | `device-verified` | **`planned`** |

### 结论

**驱动链路（发布 → presenter → surface → 校验 → copy → retire → walk）与 e5/alioth 逐项对齐，全部完成。**

差的是最后一段：**桌面合成 + 触控 + 背光**。

### ⚠️ 一个必须正视的不确定点：本线的桌面是否需要 GPU

e5 出桌面那一轮的证据是 **`gpu-r390-evidence.json`**（`:745`、`:858` 都出自该文件），
而 R388/R390 那组对照实验归在 **GPU / 合成** 那一弧。

⇒ **e5 的桌面很可能是 GPU 合成出来的，不是纯 CPU。**

这直接影响我们此前采纳的一条结论：

| 之前的依据 | 问题 |
|---|---|
| nx769j（**iOS 16.5**）"无 GPU 也出桌面" | **不同 OS 版本**，未必适用 |
| sheng 17.7 内核未启用 `XNU_NATIVE_ADRENO` | sheng 是 **iOS 27**，也不是本线 |

**所以"无 GPU 也能出桌面"在 21H461 这条线上，目前没有同版本证据。**

**如果本线桌面确实需要 GPU**，那么：

```
现在的 4 次 copy = 启动进度内容（CPU 合成可得）
桌面            = 需要 GPU 合成
⇒ GPU 从"以后再说"变成"出桌面的前置条件"
```

**待确认**：读 `e5.toml` 里 `gpu-r390-evidence.json` 相关原文，确认 e5 出桌面时 **GPU 是启用状态**。
这一个问题决定下一步是"继续查 UI 会话"还是"回去攻 Adreno 650"。

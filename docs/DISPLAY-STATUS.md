# 显示子系统状态

> 最后更新：2026-11-20。今天从"只有固件帧缓冲"推进到"屏幕上显示干净的苹果 logo"。
> 完整证据链：`docs/SPRINGBOARD-TRAP-STATUS.md`、`docs/DISPLAY-PORT-NOTES.md` §1–26。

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
| `docs/SPRINGBOARD-TRAP-STATUS.md` | SpringBoard 崩溃的完整调查（20+ 轮真机），§9 是结案 |
| `docs/DISPLAY-PORT-NOTES.md` | 显示移植全过程，§1–26 含每轮反汇编证据 |
| `plans/PROJECT-STATUS.md` | 项目总状态 |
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

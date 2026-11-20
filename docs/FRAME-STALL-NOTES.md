# FRAME-STALL-NOTES — dagu 屏幕停在苹果 logo 的取证笔记

> 目标问题：**"为什么合成器不再交帧"**（backboardd 停止向 IOMobileFramebuffer 提交 swap）。
> 纪律：每个论断带 `文件:行号`；无出处标「待验证」；找不到写「未找到」，不编。
> 状态：**进行中**（逐块追加，随时可中断）。

---

## 0. 环境与基线（一次性记录）

| 项 | 值 |
|---|---|
| Mac 仓库（权威） | `ssh mymac@192.168.8.34` → `/Users/mymac/Desktop/work/unixnu-dagu-3` |
| 坏日志（本次，skipsetup） | `bootlog/boot-skipsetup-20261120/untagged-3e8ef2f1/msgbuf.txt`（1729 行，末日 t=176.323） |
| 好日志（对照，boot-final） | `bootlog/boot-final-20261120/untagged-1e52dd83/msgbuf.txt`（1184 行，末日 t=284.403） |
| glue 源码（Windows 侧副本） | `tmp/DaguDisplayGlue.cpp`。**注意**：`mirror/UniXNU-dagu/package/` 下只有 `DaguPkg/`，**没有** `DaguDisplayGlue.cpp`（`mirror` 快照不全），Mac 侧路径按任务书为 `UniXNU-dagu/package/DaguDisplayGlue.cpp` |
| 驱动源码（只读，镜像） | `mirror/UniXNU/drivers/GopFramebuffer/` |
| 参考实现 | `mirror/refs/UniXNU-sheng/package/LegacyDisplayProbe.cpp`（另有 `mirror/refs/UniXNU-umi/package/legacy-display/LegacyDisplayProbe.cpp`） |

### 日志头（`header.txt`）对照

| 字段 | 坏日志 | 好日志 |
|---|---|---|
| `boot_id` | 1049555697 | 508747139 |
| `msg_bytes` | 152591 | 139748 |
| `uptime_s` | 121 | 258 |
| `rounds` | 298 | 632 |
| `write_errors` | 0 | 0 |
| `state` | 2 | 2 |
| 最后一条内核日志 t | **176.323** | 284.403 |

> 观察：两版 `uptime_s` 都**小于**日志末行时间戳（121↔176、258↔284），且 `uptime_s ≈ rounds × 0.406`（121/298=0.406，258/632=0.408）。
> 推断：`uptime_s`/`rounds` 是 BootLog 写者自己的累加计数，**不是**内核 uptime；header 在最终 msgbuf 拷贝之前写入。
> **待验证**：坏日志到底是"系统在 176.3s 停止 kprintf"还是"日志窗口在 176.3s 被导出"。这决定后面 §3 的证词强度。

---

## 3. 日志直接证据（问题 3）— 已完成

### 3.1 头条：坏日志的显示流水线**正好断在 copy 之前一格**

好日志（完整流水线，一次 swap 的全套动作）：

```
760:[  129.739674]: DAGU-SWAP: validate=1 accepted=1 reason=0 request=... surface=... display=1600x2560
824:[  130.498738]: DAGU-DISPLAY P5: prepare_scanout call=1 -> true
825:[  130.547440]: DAGU-DISPLAY P5: prepare_scanout call=2 -> true
827:[  130.673939]: DAGU-DISPLAY P5: copy=1 ticks=2204463 bytes=16384000
828:[  130.686182]: DAGU-DISPLAY P5: transfer=1 status=0x0 bytes=16384000 request=0xfffffff52391e000
832:[  130.728135]: DAGU-DISPLAY P5: retire=1
```
（`bootlog/boot-final-20261120/untagged-1e52dd83/msgbuf.txt:760,824-832`）

坏日志（同样的前两格，然后**日志结束**）：

```
1664:[  175.515781]: DAGU-SWAP: validate=1 accepted=1 reason=0 request=... surface=... display=1600x2560
1728:[  176.275680]: DAGU-DISPLAY P5: prepare_scanout call=1 -> true
1729:[  176.323441]: DAGU-DISPLAY P5: prepare_scanout call=2 -> true
     <-- 文件结束，共 1729 行
```
（`bootlog/boot-skipsetup-20261120/untagged-3e8ef2f1/msgbuf.txt:1664,1728-1729`）

坏日志中 `P5: copy` / `P5: transfer` / `P5: retire` 出现次数 = **0**（grep 计数 0）。

**逐拍时延对齐（这是本节最硬的证据）：**

| 事件 | 好日志 (t) | 坏日志 (t) | Δ |
|---|---|---|---|
| `validate=1` | 129.739674 | 175.515781 | — |
| `prepare_scanout call=1` | 130.498738（+759 ms） | 176.275680（+760 ms） | 时延**一致** |
| `prepare_scanout call=2` | 130.547440（call1+48.7 ms） | 176.323441（call1+47.8 ms） | 时延**一致** |
| `copy=1` | 130.673939（call2+126.5 ms） | **无** | — |
| 日志末行 | 284.403（远晚于 copy） | 176.323（= call=2 同一毫秒） | — |

结论（**谨慎**）：坏日志执行到 `prepare_scanout call=2` 为止，与好日志**逐拍吻合**；随后缺 `copy=1`。
但**日志在 call=2 之后 0 ms 就结束**，而好日志的 `copy=1` 发生在 call=2 之后 126 ms。
→ 单凭这份日志**无法区分**「流水线卡死」与「采集窗口刚好在那里截止」。**必须重新采集一个更长的窗口**（见 §3.4）。

**证据强度定级**：`validate=1 → prepare_scanout call=1/2` 一致 = **强证据**（说明坏日志走的代码路径与好日志完全相同，不是错误分支）。
`copy` 缺失 = **弱证据 / 不可用**（窗口太短）。

### 3.2 坏日志里唯一一次 swap 的来源是 backboardd（新增证据）

`DAGU-SURF` 把 surface 前 0x3a0 字节整块 dump 出来了。其中：

```
175.803736: DAGU-SURF: +0x240=0000000000000000 fffffff8251294e8 72616f626b636162 0000000000006464
175.828970: DAGU-SURF: +0x280=0000000000000000 0000000000000000 72616f626b636162 0000000000006464
```
（`bootlog/boot-skipsetup-20261120/untagged-3e8ef2f1/msgbuf.txt:1685,1687`）

`0x72616f626b636162` 小端解码 = `"backboar"`，紧随的 `0x6464` = `"dd"` → 偏移 `+0x244` 处是 ASCII 字符串 **`"backboardd"`**（在 surface 上出现两次，`+0x244` 与 `+0x284`）。

→ 说明这次唯一被提交的 swap，其 IOSurface 的创建者/所有者名就是 **backboardd**。
→ **反证**：backboardd 并非"从没交过帧"或"根本没打开 user client"，它**成功走通了一次完整 swap 并被接受**（`accepted=1 reason=0`，`:1664`）。
→ 因此问题不是"backboardd 打不开 IOMobileFramebuffer"，而是"交了第 1 帧之后没有再交第 2 帧"。

（同时注意好日志里 `+0x240` 一带也是同一 owner 布局，说明两版 surface 属于同一路径。）

### 3.3 两版日志的显示相关行**逐条同构**，没有新增错误

| 检查项 | 坏日志 | 好日志 | 判读 |
|---|---|---|---|
| `IOMobileFramebufferLegacy` metaclass/size match | `:193-194` `match=1` | `:193-194` `match=1` | 一致 |
| `provider was not AppleARMIODevice` | `:296`（54.815） | `:296`（26.646） | **两版都有**，非本次回归 |
| `s_map_display_type ... UserClient display type is 0` | `:725`（140.275） | `:629`（97.515） | **两版都有**，非本次回归 |
| `request_power_change second_external 0 powerstate1 fdisplaytype 0` | `:1662`（175.308） | `:758`（129.497） | **两版都有**，且都紧邻首次 swap |
| `client_observed(ret=0x0 ...)` 次数 | 3 次：140.275 / 140.403 / **158.004** | 4 次：97.515 / 97.796 / 111.099 / 131.858 | 坏日志**少 1 次**（见 §3.3.1） |
| `DAGU-SWAP validate` 次数 | **1**（175.515） | **4**（129.739 / 130.777 / 131.246 / 134.004） | 坏日志只有 1 次 |
| `[dagu] exit ... IOMFB_FDR_Loader` | `:1179` `pid=85 status=0x100 code=1`（158.067） | 未找到 | 见 §3.3.2 |

**关键时间差**：好日志首次 swap 在 **129.7 s**，坏日志在 **175.5 s**，晚 **45.8 s**。

#### 3.3.1 `client_observed` 少一次
坏日志第 3 次 `client_observed` 在 `:1178`（158.004），好日志第 4 次在 `:849`（131.858，即 swap validate=3 之后）。
坏日志缺的是"**swap 之后再开一个 client**"那一次——因为它只 swap 了一次。属**结果**而非原因，仅记录。

#### 3.3.2 `IOMFB_FDR_Loader` 退出码非 0（值得追的一条独立线索）
```
1178:[  158.004056]: DAGU-DISPLAY OBS: client_observed(ret=0x0 client=0xfffffff90b967800)
1179:[  158.067623]: [dagu] exit pid=85 comm=IOMFB_FDR_Loader status=0x100 sig=0 code=1 reason=0:0
```
（`bootlog/boot-skipsetup-20261120/untagged-3e8ef2f1/msgbuf.txt:1178-1179`）

- `IOMFB_FDR_Loader` = "Framebuffer Data Repository Loader"（显示标定/FDR 数据加载器）。它先 `client_observed(ret=0x0)` 成功打开 user client，**63 ms 后**以 `status=0x100 code=1` 退出。
- 好日志里 **未找到**该进程的任何 exit 记录（grep `IOMFB_FDR_Loader` → 无命中）。
- 但它发生在 **158 s**，距离首次 swap（175.5 s）还有 17 s，**时间上不是 swap 的直接前因**。
- **怀疑度：中低**。理由：logo 能上屏说明扫描输出不需要 FDR 数据；但若 backboardd 后续要读标定/亮度信息而该服务已死，可能阻塞后续 commit。**待验证**。

### 3.4 缺什么证据（可执行的补采要求）

**结论：现有坏日志不足以判定"合成器停止交帧"的机制。** 补采要求：

1. 停在 logo 后**再等 60~120 s 才导出日志**（当前窗口在 `prepare_scanout call=2` 后 0 ms 截止）。
2. 导出后必须在日志尾看到**持续的心跳**（`CoreAnalyticsHub::handleNagTimerExpiry` 每 ~0.5 s 一条），才能证明"内核还活着且仍在写 kprintf"。
   - 好日志就是这样：`:284.403` 处仍是 CoreAnalyticsHub，说明系统活到 284 s。
   - 坏日志最后一条 CoreAnalyticsHub 是 `:1702`（t≈175.100，注意时间戳被拼接串行 `175.1008752`，属日志交错污染），之后只剩 `prepare_scanout`。
3. 若补采后仍**没有任何** `copy`/`transfer`/`retire` → 可确认卡在 `prepare_scanout` 之后；
   若出现 `copy` 但无 `transfer`/`retire` → 卡在同步传输；
   若整套都出现但屏幕不动 → 问题在扫描输出/GOP 侧而非合成器。

---

## 1. backboardd 交帧的前提条件（问题 1）— 已完成

### 1.0 先纠正一个前提：我们的 `IOMobileFramebuffer` 用户客户端接口**不是我们写的**

dagu 的做法不是"重新实现一族 `IOMobileFramebuffer`"，而是**继承内核里保留的原始
`IOMobileFramebufferLegacy` 元类**，只覆盖少数虚函数：

- glue 里把原始元类地址钉死并断言一致：`tmp/…DaguDisplayGlue.cpp:52-54`
  `kExpectedLegacyMeta = 0xfffffff006b35940`、`kExpectedLegacySize = 0x18a0`。
- 真机日志确认命中：`msgbuf.txt:193-194`（坏日志）
  `IOMobileFramebufferLegacy metaclass 0xfffffff006b35940 (expected 0xfffffff006b35940) match=1`
  `classSize=0x18a0 (expected 0x18a0) match=1`
- 构建脚本 `UniXNU-dagu/scripts/build-gop-display-dagu.py:293-331` 的 `build_bindings()`
  会为 `NativeLegacyDisplay` vtable 里**每一个**名字含 `25IOMobileFramebufferLegacy` 的槽
  绑定候选镜像里的原始地址，并在
  `build-gop-display-dagu.py:325-328` **硬失败**于任何未绑定的原始族导入：
  ```
  unbound = sorted(name for name in undefined
                   if '25IOMobileFramebufferLegacy' in name and name not in bindings)
  if unbound: raise SystemExit('original-family imports without a verified slot: ...')
  ```

**结论**：`IOMobileFramebufferUserClient` 的 external method 表（`s_map_display_type` 等）
跑的是**苹果原代码**，不是我们的空实现。日志直接证据：坏日志 `:725`（好日志 `:629`）
`IOMobileFramebufferUserClient::s_map_display_type(...) UserClient display type is 0`。
→ **问题 1 的答案不是"我们少实现了一个 external method"**，这条路在构造上就被堵死了。

### 1.1 已经被真机证实**满足**的前置条件

| 前置条件 | 证据 |
|---|---|
| 用户客户端能打开显示 | `client_observed(ret=0x0)` 3 次（坏）`msgbuf.txt:725,726,1178`；4 次（好）`:628,630,704,849` |
| display type 可映射 | `s_map_display_type` 返回正常，`:725` / `:629` |
| 电源状态可切换 | `request_power_change second_external 0 powerstate1 fdisplaytype 0`，`:1662` / `:758` |
| surface 几何/格式可校验 | `DAGU-SURF: match +0x058=0x640 / +0x060=0xa00 / +0x068=0x1900 / +0x080=0x42475241`，`:1697-1700` |
| swap 被接受 | `validate=1 accepted=1 reason=0`，`:1664` |

### 1.2 唯一**不满足**的前置条件：合成器的 vsync 消息

驱动里有一段决定性注释（`UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp:106-110`）：

> "Display refresh tick (boot-arg vsync=<Hz>, 0 or absent: off). The original family sends
> the compositor's vsync message (type 5) through `native_legacy_vsync_notify`, **the
> unchanged original sender**, but only a platform subclass calls it from the panel's
> vblank and that subclass is not part of this port: **without it the render server never
> saw a vsync**. The GOP scanout has no vblank interrupt, so a work-loop timer stands in
> for it **while at least one client has vsync notifications enabled**."

对应的机制（同一文件）：

- `vsyncWanted()`（`:437-439`）读实例偏移 `kLegacyVsyncClients` 处的 client 队列头。
- `armVsync()`（`:441-447`）："**Selector 72** 的 vsync client 注册最终走到
  `kickSwapQueue`（slot 290），由它装填 tick；最后一个 client 移除后 tick 自行停止。"
- `vsyncTick()`（`:449-457`）每拍调用 `native_legacy_vsync_notify(this, now, continuousTime, interval)`
  并向 `native_legacy_vsync_observed` 上报事件码 1（sent）。
- `startVsync()`（`:459-473`）条件：`hz && hz<=240 && primary && bootMapping && !vsyncTimer`。

即：**backboardd 用 selector 72 注册 vsync client 之后，就把帧节奏交给 vsync 消息；
驱动用 60 Hz 定时器合成 vsync，但交付那一步是我们提供的 hook。**

---

## 2. 我们的 IOMobileFramebuffer 缺什么（问题 2）— 已完成

### 2.0 关键鉴别工具：参考板把这两个 hook **绑到原始方法**，不是写空函数

`mirror/refs/UniXNU-sheng/scripts/gen-board-abi.py:333-334`：

```python
'_native_legacy_vsync_notify': (entry, '__ZN25IOMobileFramebufferLegacy26swap_notify_dispatch_gatedEyyy'),
'_native_legacy_set_refresh_properties': (entry, '__ZN25IOMobileFramebufferLegacy27setDisplayRefreshPropertiesEv'),
```

即参考板（能出桌面）里：

| hook | 参考板绑定到 | 语义 |
|---|---|---|
| `native_legacy_vsync_notify` | `IOMobileFramebufferLegacy::swap_notify_dispatch_gated(u64,u64,u64)` | **原始 vsync 消息分发器**（给合成器发 type-5） |
| `native_legacy_set_refresh_properties` | `IOMobileFramebufferLegacy::setDisplayRefreshProperties()` | 发布 `IOMFBDisplayRefresh` 属性 |

具体地址也在参考构建里写死：`mirror/refs/UniXNU-sheng/scripts/build-gop-legacy-display.py:164,176`
（`0xfffffff005796720` / `0xfffffff00579ebb8`）；ABI JSON 侧同样记录：
`mirror/refs/UniXNU-sheng/scripts/legacy-display-24A446.json:1558-1559`
（`"_native_legacy_vsync_notify": "0xfffffe000a292ad4"`）。

### 2.1 为什么这两个 stub 能"逃过"构建期的完整性检查（重要）

`build-gop-display-dagu.py:325-328` 的未绑定检查**只匹配 C++ mangled 名**含
`25IOMobileFramebufferLegacy` 的符号。而 `native_legacy_vsync_notify` /
`native_legacy_set_refresh_properties` 是 **C 名字**（`NativeLegacyDisplay.cpp:111,118`
声明为 `extern "C"`），并且由 `DaguDisplayGlue.cpp` 提供了定义，链接自然成立。
→ **这两个 hook 是我们唯一能"以空实现冒充"的一类接口，而构建系统不会报警。**

### 2.2 怀疑度排序（按"backboardd 真的可能需要"而非"我们 stub 了"）

#### ① `native_legacy_vsync_notify` = `{}` — **高度可疑（首要嫌疑）**

- 我们：`UniXNU-dagu/package/DaguDisplayGlue.cpp:632`
  `void native_legacy_vsync_notify(void *, uint64_t, uint64_t, uint64_t) {}`
- 参考：绑定到原始 `swap_notify_dispatch_gated`（§2.0）。
- 机制：若 backboardd 已用 selector 72 注册 vsync client，60 Hz tick 会照跑，
  但**交付被吞掉**，合成器永远等不到下一次 vsync → 只出 1 帧后静止。
- 与症状的吻合度：**极高**。`1 次 swap + 系统活着 + 零崩溃 + 无 panic`
  正好是"等一个永不到来的回调"的形状。
- **反证/风险（必须诚实标注）**：参考板自己的注释说 sent 常为 0
  （`LegacyDisplayProbe.cpp:246-247`："sent stays 0 while no client asks for vsync
  messages: **the macOS render server paces itself with its own display timer at the
  published refresh interval**"）。若 iPadOS 的 render server 也自带 1/60 心跳，
  则该 stub 不致命。**待验证**：本机是否真有 client 调 selector 72。

#### ② 完全没有可观测性 — **不是 bug，但让 ① 无法被证/伪**

`native_legacy_vsync_observed` 我们写成空函数：`DaguDisplayGlue.cpp:343`
`void native_legacy_vsync_observed(unsigned, unsigned) {}`
参考板则把它做成计数器 + 环形缓冲（`LegacyDisplayProbe.cpp:236-243`），
并有 `native_legacy_prepare_report()` 汇总
`sent/arms/idle/late/start/refresh`（`LegacyDisplayProbe.cpp:250-251`）。

→ **现在日志里"没有 vsync 事件"这件事完全无法区分"tick 没跑"与"tick 跑了但没记"。**
这是本次排查最大的观测盲区。**建议单行改动**：让 `vsync_observed` 打印前几次事件
（`0=armed 1=sent 2=idle 3=late 4=started 5=refresh`）。

#### ③ `native_legacy_set_refresh_properties` = `false` — **降级为"不相关"**

- 我们：`DaguDisplayGlue.cpp:601` `return false;`
- 但调用点有前置条件：`NativeLegacyDisplay.cpp:566`
  `if(primary && hz>60 && hz<=240) native_legacy_set_refresh_properties(this);`
- 而 dagu 的启动参数是 `vsync=60`（**已核对**：`UniXNU-dagu/board.toml:179`
  `"vsync=60", "vsync-fixed=1"`）。`hz=60` → `hz>60` 为假 → **该函数根本不会被调用**。
- `getRefreshAttributes` 同样在 `hz<=60` 时提前 `return true` 走原始通用值
  （`NativeLegacyDisplay.cpp:583` `if(hz<=60 || hz>240)return true;`）。
- → **排除**。这是"我们 stub 了但 backboardd 不需要"的典型例子。
  （除非把 `vsync=60` 改成 >60 才会踩到，那时两个 hook 都得先补上。）

#### ④ `native_legacy_gpu_offer` / `native_adreno_fences*` = false — **已排除（已知事实 5）**

`DaguDisplayGlue.cpp:600-603`。官方 device-record 记 nx769j/alioth 无 GPU 也出桌面，
"iOS still composes on the CPU (backboardd is not a GPU client)"，故与本次无关。

#### ⑤ `IOMFB_FDR_Loader` 非 0 退出 — **中低怀疑，独立线索**

见 §3.3.2（坏日志 `:1179`，`status=0x100 code=1`，好日志里未找到）。

### 2.3 顺带发现的文档漂移（不影响结论）

`DaguDisplayGlue.cpp:230-232` 的注释仍写着
"the accessors are still zero stubs, so these stay 0 until they are implemented"，
但 7 个 surface 访问器其实已在 `DaguDisplayGlue.cpp:509-590` 实现了。
另外：`tmp/DaguDisplayGlue.cpp`（Windows 侧）是 **462 行的陈旧副本**，
surface 访问器全返回 0/nullptr（`tmp/…:165-171`），**不可作为分析依据**；
Mac 侧才是 882 行真身。以后排查请只读 Mac。

---

## 4. device-record 摘录（问题 4）— 已完成

> 路径前缀：`UniXNU/docs/.vitepress/device-records/`（Windows 侧镜像 `mirror/UniXNU/docs/.vitepress/device-records/`）。
> 注意：这些 toml 的 `findings = [...]` 是**超长单行数组**，所以"行号"指向该数组所在行。

### 4.1 ★ 最强旁证：另一块板（e5）记录了**同款**"合成器停在几十帧"故障，根因是 vsync/FrameInfo 传输

`e5.toml:443`（findings 数组内，R388-R390 段）：

> "R388-R390 pin the FrameInfo advertisement as load-bearing: opaque213 answering
> count1/Success (empty 64-byte key, transport0, still no completion reports in slot337) is
> **REQUIRED for the desktop composite**. R388 with e5-frameinfo=0 (count0/Unsupported)
> boots identically to R387 then **stalls the BGRA UI session at 16 frames of boot-progress
> content** (source_rgb stays ~8k px; R387 jumps to ~79k at frame5), the main render client
> keeps fi=0 (R387 fi nonzero), UnityPosterExten and ShortcutsTopHits crash, and
> ui-ready automation never arms. R389 reproduced the identical failure by accident
> (toml-inherited value, kept as a determinism control) and R390 restored e5-frameinfo=1 …
> desktop at 79k px, complete Settings navigation …"

同一行里的 R387 段描述了那条传输是什么：

> "R387 candidate restores native Mach FrameInfo transport: original slot336 true skips
> reference initialization for an unsupported shared queue. … The replacement walks only
> native live lists under their command gate, checks node+0x18 ports and **uses two/six-word
> FrameInfo/vsync payloads**."

**判读**：FrameInfo / **vsync 的 Mach 负载**是"桌面能合成出来"的必要条件，而不是锦上添花。
这与 §1.2 中驱动注释"without it the render server never saw a vsync"完全一致，
与我们 `native_legacy_vsync_notify = {}` 的现状直接冲突。**这是本次排查最有力的外部证据。**

### 4.2 e5 的另一条：selector 6 是一个**等待循环**，vsync 节奏靠它

`e5.toml:498`（summary 字段）：

> "r116-r122 walk-to-vsync arc: v20 (slot 200 zero-fill + 203) made ALL 18 external
> selectors green; v22 cached the provider at +0x1640 (original start bails
> non-AppleARMIODevice leaving it NULL); v23 armed +0x1788 bit0 and +0x16d4 producing the
> first non-null +0x16d0 event token (event_config executed); v24 A/B showed flag direction
> not decisive; **v25 restored the sel-6 wait loop with a 3-timeouts-per-success vsync
> cadence (F 30 to 49, method volume +14%)**"

**判读**：`selector 6` 是用户客户端里"等 vsync/事件"的那条路；没有它，帧数 F 停在 30 左右。
→ 支持"合成器需要 vsync 才会有后续帧"，也再次说明**这类返回值为 0/超时的 stub 是致命的**。

### 4.3 alioth：早期"一帧都不交"，修好后 swap 正常

`alioth-bangbang0822.toml:279`：

> "Measured 2026-10-27 on boot-usb34: the lock screen is stable, **SWAP calls=7 ok=7 rej=0**,
> and **backboardd creates its resources with kret=0**. **Earlier builds never submitted a
> frame at all.**"

同一行 `:296` 记录了另一类"桌面停在原地"：

> "Explain the transfer storm that makes **the desktop stop updating once it is touched**. …
> the same image behaved two ways: one boot accepted 401 swaps with 401 prepare calls and
> answered touch, another **accepted 4 swaps while native_legacy_prepare_calls reached
> 121717 in thirty seconds**, and the screen stopped following the finger …"

**判读**：`accepted 4 swaps` 而 `prepare` 暴走 12 万次 —— 说明"提交数骤降"可能有
**两条完全不同的成因**：等 vsync（本笔记首要假设），或 prepare/transfer 路径被风暴占死。
后者会在日志里留下巨量 `prepare_scanout`；而我们坏日志只有 2 次 `prepare_scanout`，
**不支持**这条成因。

### 4.4 桌面**不需要 GPU**（补充已知事实 5 的出处）

- `alioth-bangbang0822.toml:300`："With the documented default `sheng-dpu-scanout=0` the
  display milestone is met: ds=1, own=1, **sw 84/84/0 with prep 168**, PANEL nonblack
  515/1000 luma 125, tf 13377, deaf=00, and **the owner confirmed the desktop was visible**"
- `alioth-bangbang0822.toml:376`："**No frame is presented yet (GPUSWAP validate 0); the
  panel content is the CPU copy path.**"

→ 桌面是 CPU copy 路径出的，GPU 提交可以是 0。与已知事实 5 吻合，**排除 GPU 方向**。

### 4.5 两块板明确写"没有 vsync 源"却仍然出了画面 —— 需要解释

- `d1x.toml:272`："The text console is not disabled on the first swap, there is no presenter
  thread, no screen surface reserve and **no vsync source**."
- `dby-w09.toml:189`："No hardware cursor, **no vsync-driven swap accounting** and no
  DPU-specific timing on this SoC: the path is a GOP-backed legacy scanout."

**这不是反证，但要写清楚**：这两条描述的是"**我们内核这边没有真正的 vblank 中断源**"
（dagu 也一样：GOP 扫描输出没有 vblank，见 `NativeLegacyDisplay.cpp:109`），
而驱动正是用 **60 Hz work-loop 定时器替代** vblank 来合成 vsync。
换言之"没有 vsync 源"≠"没有 vsync 交付"：定时器照样要调 `native_legacy_vsync_notify`。
所以 4.5 与 4.1 不矛盾——真正的差异在**交付**那一步，而那一步正好是我们的空 stub。

### 4.6 dagu 自己的 device-record 里**没有**可用信息

`dagu.toml`（494 行）目前只写到"显示尚无组件被选中"：
- `dagu.toml:229`："No framebuffer handoff, stride or pixel format has been measured on
  device. **No display component is selected.**"
- `dagu.toml:226`（要求的验收）"A known frame appears with the documented 1600 x 2560
  geometry and color format, and backlight control works."

→ 关于合成器/交帧的段落，`dagu.toml` 里**未找到**。

---

## 5. 结论与建议（汇总）

### 5.1 一句话结论

**不是"缺一个 user client external method"，也不是 GPU。** 我们的显示栈把**原始
`IOMobileFramebufferLegacy` 家族代码完整继承**（构建期有硬校验），backboardd 打开 client、
校验 surface、提交 swap 全部成功（`accepted=1 reason=0`）。唯一被我们**以空实现冒充**、
且**合成器确实依赖**的那一环，是 **vsync 消息的交付**（`native_legacy_vsync_notify`）。
它一旦为空，合成器交出第 1 帧后就在等一个永不到来的 vsync —— 与"屏幕停在 logo、
进程都在、零崩溃、无 panic"完全同形。

**证据强度**：`推测（有强外部旁证）`，**尚未在 dagu 上直接证实**。证伪/证实只需两步（见 5.2）。

### 5.2 建议的下一步（按性价比排序，均为一两行改动）

1. **补 1 行观测**：`native_legacy_vsync_observed`（`DaguDisplayGlue.cpp:343` 现为空）
   打印前 ~8 次事件（`0=armed 1=sent 2=idle 3=late 4=started 5=refresh`）。
   - 日志出现 `armed`/`sent` → tick 在跑，**确认是交付被吞**，坐实首要嫌疑。
   - 完全没有 → 根本没有 client 注册 selector 72，问题在别处（转向 §3.4）。
2. **补采日志**：停在 logo 后**再等 60~120 s** 才导出（当前窗口在 `copy` 前 126 ms 截止，
   §3.4）。要能看到持续 `CoreAnalyticsHub` 心跳，证明内核仍活。
3. 若第 1 步确认为"交付被吞"：把 `native_legacy_vsync_notify` 从 `{}` 改为转发到原始
   `IOMobileFramebufferLegacy::swap_notify_dispatch_gated`（参考板做法，
   `gen-board-abi.py:333`）；同时给 `build-gop-display-dagu.py` 的绑定表加这条 C 名字，
   并把 §2.1 的"未绑定硬失败"检查扩展到 `native_legacy_*` 一族，防止同类空实现再次蒙混过关。

### 5.3 明确**排除**的方向

| 方向 | 排除依据 |
|---|---|
| 缺 user client external method | dagu 继承原始家族类，构建期 `build-gop-display-dagu.py:325-328` 硬校验；日志 `:725` 是原始代码在跑 |
| GPU / Metal | device-record `alioth:300,376`：CPU copy 路径就能出桌面 |
| `set_refresh_properties` 返回 false | `vsync=60`（`board.toml:179`）→ `hz>60` 不成立 → 该函数**从不被调用** |
| prepare/transfer 风暴 | 坏日志 `prepare_scanout` 仅 2 次（`msgbuf.txt:1728-1729`），无 `copy`/`transfer`/`retire` |
| 崩溃 / panic | 已知事实 4：零崩溃、131 进程 |

### 5.4 未找到 / 待验证清单

- 未找到：`dagu.toml` 中任何关于合成器交帧的记录（§4.6）。
- 未找到：`IOMFB_FDR_Loader` 在好日志里的任何 exit 记录（§3.3.2）。
- 未找到：坏日志里 selector 72 / vsync client 注册的任何痕迹（因为 `vsync_observed` 是空函数）。
- 待验证：坏日志"停在 176.323 s"是采集截止还是内核停止 kprintf（§0 表下注、§3.4）。
- 待验证：`DAGU-SWAP ... masks=` 两版不同（好 `0x1,0x0,0x0`，坏 `0x80000007,0x80000006,0xff000000`，
  `msgbuf.txt` 好 `:836` / 坏 `:1666`）—— 是请求内容差异还是 `DAGU_REQ_MASKS` 偏移读取越界，**未定**。
- 待验证：`IOMFB_FDR_Loader` 退出码 1（`status=0x100`）是否影响后续帧（§3.3.2）。

---

## 6. 第二轮：首要嫌疑修正为 slot 213，并已出观测+修复版镜像

### 6.1 ★ 修正 §2.2 的怀疑度排序：`supportedFrameInfo`（slot 213）升为第一位

**我们自己的驱动把这个能力查询写死成"不支持"**：

```
UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp:982-985（改动前）
    IOReturn supportedFrameInfo(uint32_t,uint32_t *count,char *key,uint32_t *mask) override {
        if(!count || !key || !mask)return kIOReturnBadArgument;
        *count=0;*mask=0;bzero(key,64);return kIOReturnUnsupported;   // <-- count 0 + Unsupported
    }
```

外部强证据（同一块板独立复现了我们的症状并定位到这一处）：

`docs/.vitepress/device-records/e5.toml:443`（findings，R388-R390）：

> "R388-R390 pin the FrameInfo advertisement as load-bearing: **opaque213 answering
> count1/Success** (empty 64-byte key, transport0, still no completion reports in slot337)
> is **REQUIRED for the desktop composite**. R388 with **e5-frameinfo=0 (count0/Unsupported)**
> boots identically to R387 then **stalls the BGRA UI session at 16 frames of boot-progress
> content** … ui-ready automation never arms. … R390 restored e5-frameinfo=1 … desktop."

`e5.toml:448`（configuration）："The presenter advertises Mach FrameInfo **transport0 with
count1** and boolslot336=false; **r388-r390 prove this advertisement** (not the reports,
which remain unimplemented in slot337) **is required for the desktop composite**."

**为什么这比 vsync 更贴合症状**：e5 的失败形态是"跑了几帧后 UI 会话停在原地、
进程都活着、无崩溃"——与我们"只交了 1 次 swap、SpringBoard 在跑、零崩溃"同形。
而 slot 213 在我们的 roster 里确实是**抽象槽**：
`build-gop-display-dagu.py:213` `virtual IOReturn supportedFrameInfo(...)=0;`，
构建日志 `abstract slots: [211, 213, 245, 246, 306, 307, 337, 338, 345]`。

**参考板为什么不踩这个坑**：sheng 从不覆盖 slot 213
（`build-gop-legacy-display.py:92` 只把它声明成 `=0`，`LegacyDisplayProbe.cpp` 里搜不到
`supportedFrameInfo`），它保留了**苹果原始实现**的答案；dagu 的 `NativeLegacyDisplay`
反而把它覆盖成了 Unsupported。

### 6.2 count / mask / key 取值的依据（不编）

| 输出 | 取值 | 依据 |
|---|---|---|
| `*count` | **1** | e5 R388/R448 两处都写 "count1"，且 count0 是对照组的失败值 |
| 返回值 | **kIOReturnSuccess** | 同上，"count1/**Success**"；count0/Unsupported 是失败对照组 |
| `*mask`（第 4 个输出，即 e5 说的 transport） | **0**（不改） | e5 "**transport0**"；签名第 4 个输出就是 transport，且原代码已写 0 |
| `key` | 64 字节全 0（不改） | e5 "**empty 64-byte key**"；原代码已 `bzero(key,64)` |

→ **实际只改两个值**：`*count` 0→1、返回值 Unsupported→Success。其余保持原状，
因为它们本来就等于 e5 记录里的值。ABI 签名侧另有独立佐证：
`refs/UniXNU-sheng/scripts/legacy-display-24A446.json:1818-1819`
`"supportedFrameInfo": ["supportedFrameInfo_106925", "EjPjPcS0_"]`
—— `EjPjPcS0_` 正是 `(uint32_t, uint32_t*, char*, uint32_t*)` 的 Itanium 编码，与我们的原型一致。

**标注**：`*mask` = transport 这个映射关系是**推断**（e5 的字段名未直接对应到参数名），
但因原值已是 0 且 e5 要求 0，改动为零风险；**真机需验证**。

### 6.3 组件编译落点：情况 C（符号链接），patch 走"拷副本再编译"

```
out/dagu/ipados-17.7.11-21H461/dagu/tree/drivers/GopFramebuffer
  -> /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU/drivers/GopFramebuffer
```
- `feeds/` 在设备 out 下**不存在** → 不是情况 A。
- `tree/drivers/` 下 14 项**全是符号链接** → 不是情况 B。
- `build-gop-display-dagu.py:412` `component = (args.component or tree/'drivers/GopFramebuffer').resolve()`
  带 `.resolve()` → 编译的就是官方路径，**铁证**。

因此按 `patches/shengufs-dagu.patch` 的模式：新增
`UniXNU-dagu/patches/gop-display-frameinfo.patch`，并在
`build-gop-display-dagu.py` 加 `apply_board_patches()`：把组件 `copytree` 到
`out/.../build/native-legacy-display/component-src/`，在副本里 `patch -p1`，从副本编译。

**为什么放树内安全**：内核链接后会用
`build-xnu-4k-baseline.sh:690-692` 重新哈希 `report['source_sha256']` 里记录的路径；
`report_key()`（脚本 :371-377）对树内路径返回**树相对路径**，所以记录的正是被编译的那份副本，
校验自洽。构建日志已确认：
`component source: …/component-src (patched: gop-display-frameinfo.patch)`。

### 6.4 本轮产物（均已 `verify-boot-artifacts: OK`）

| 产物 | sha256 |
|---|---|
| `kernel/kernel.macho` | `46efe709a6beb0761420b64180becd40d4ef8244b4fe32f98454a8b42d4509de` |
| `payload/payload.img` | `246d388c8161012b138b60e657cab94aaee002d47c86d3b6451d13dad7a25876` |
| `boot/boot.img`（**可刷**） | `df8ccf21b52728c8bd6cc2574337f94596270e4436ad79f8cc3a2b1bb2782e36` |
| `libNativeLegacyDisplay.late.a` | `9228dbb1dd54e954f029d6606173ede7351d17564067cbdf9b5c35cfa11b7242` |

`kernel_args` 未改动（仍是 `vsync=60 vsync-fixed=1 …`），本轮只动一个变量。

### 6.5 反汇编验证（不是只 grep strings）

`llvm-objdump -d libNativeLegacyDisplay.late.a`，`__ZN19NativeLegacyDisplay18supportedFrameInfoEjPjPcS0_`：

```
13f8: mov  w0, #0x2c2 / movk w0, #0xe000, lsl #16   ; kIOReturnBadArgument 早退
1420: cmp  w8, #0x7                                  ; IOLog 上限 8 次
1438: bl   ...                                       ; 重定位 = ARM64_RELOC_BRANCH26 _IOLog
1440: mov  w0, #0x0                                  ; kIOReturnSuccess
144c: mov  w8, #0x1 / str w8, [x21]                  ; *count = 1
1454: str  wzr, [x20]                                ; *mask  = 0
1458: movi.16b v0, #0x0 / stp q0,q0,[x19,#0x20] / stp q0,q0,[x19]  ; bzero(key,64)
```
另一侧（vsync 观测）也已验证：`cmp w8,#0x13`（20 行上限）+ `bl`→`_kprintf`，
驱动侧重定位表里有 1 个 `bl _native_legacy_vsync_notify`、7 个 `bl _native_legacy_vsync_observed`。

### 6.6 刷机后要读的四行（判据）

1. `DAGU-VSYNC: observed event=…` —— 出现=60 Hz tick 在跑；完全不出现=没有 client 注册 selector 72。
2. `DAGU-VSYNC: notify call=…` —— 出现=交付被吞（tick 跑了但合成器收不到）。
3. `DAGU-FRAMEINFO: call=…` —— **出现=backboardd 确实查 slot 213**，FrameInfo 假设成立；
   完全不出现=它根本不查 213，FrameInfo 假设作废，回到 vsync。
4. `DAGU-SWAP: validate=N` 的 N 是否 >1，以及屏幕是否变成 SpringBoard 界面。

> 建议：停在 logo 后**再等 60~120 秒**再抓日志（原因见 §3.4）。

### 6.7 环境坑（本轮踩到，记下来）

- **必须带 `UNIXNU_OUT=<device>/out` 和 `--config ../UniXNU-dagu/unixnu.local.toml`**。
  漏 `UNIXNU_OUT` → 产物写进 `UniXNU/out/`（已清理，现只剩 `feeds/`）；
  漏 `--config` 在本机不致命，但 `build-all.sh` 一直带它。
- **`XNU_VERIFIED_ROOT_ARCHIVE` 需要显式导出**：`unixnu` 从不导出它，
  而 `build-xnu-4k-baseline.sh:771` 默认找 `build/verified-root-xnu/`，
  本板配方实际产出在 `build/verified-root-os-xnu-bundle/` → 不导出就报
  `test -f "$VERIFIED_ROOT_ARCHIVE" failed`。取值同官方
  `scripts/build-cpu-desktop-kernel.py:9`。
- 构建会重新生成 `UniXNU/drivers/DarwinBoot/Test/__pycache__/`（子模块内未跟踪内容，
  会让 `git status` 变脏）。刷机构建后需再删一次才能保持"官方树零修改"。
- 用 Python `read_text()/write_text()` 改仓库里带 CRLF 的文件会把整个文件刷成 LF
  （`build-gop-display-dagu.py` 原本是 CRLF）。改完要按原行尾写回，否则 diff 变成 500+ 行。

---

## 7. 第三轮：slot 306（真机已证实 FrameInfo 修对了）

### 7.1 真机结果（本轮输入）

```
DAGU-VSYNC: observed event=4 hz=60 call=1        ← 60 Hz tick 在跑
DAGU-DISPLAY P4: stage=10 … start=1 dt=1         ← 发布正常
DAGU-FRAMEINFO: call=1 count=1 mask=0 Success    ← slot 213 被查，接受了我们的答案
panic_msg=NativeLegacyDisplay: unclassified backend slot 306
          (display 0xfffffff459477000, caller 0xfffffff005796098) @DaguDisplayGlue.cpp:909
```

**两个假设被干净排除**：① vsync 交付不是瓶颈（tick 正常、事件 4=started 出现）；
② "backboardd 不查 213" 不成立——它确实查了，且接受 `count=1/Success` 后**继续往前走了**，
直到 slot 306 才被 tripwire 拦住。这条因果链是正面的强证据：修 213 让流程推进了。

### 7.2 slot 306 是什么：从我们自己的预链接镜像反推

`native_legacy_backend_guard` 在 `DaguDisplayGlue.cpp`（`noreturn`），
每个未分类槽由 `NativeLegacyDisplay.cpp:1223` 的宏生成：

```cpp
#define LEAF(n) __attribute__((noreturn,noinline)) void opaque##n() override \
        { native_legacy_backend_guard(n,this,__builtin_return_address(0)); }
    NATIVE_LEGACY_LEAVES(LEAF)
```

**caller 符号化**：`0xfffffff005796098` 落在 `IOMobileFramebufferLegacy::opaque208`
（`0xfffffff005795e14`，段 `__PLK_TEXT_EXEC @0xfffffff004920000`）起 `+0x284`。
注意它**不是**我们 `NativeLegacyDisplay` 的代码，是**苹果原始 slot 208 在调 306**。

反汇编调用点（`llvm-objcopy -I binary … --rename-section .data=.text` 把
`__PLK_TEXT_EXEC` 的字节按 aarch64 反汇编）：

```
a4: ldr  x0, [sp, #0x8]      ; this
a8: ldr  x1, [sp, #0x20]     ; 一个指针参数
ac: ldr  x8, [x0]            ; vptr
b0: ldr  x8, [x8, #0x990]    ; 0x990/8 = 306
b4: mov  w9, #0x1
b8: and  w2, w9, #0x1        ; bool true
bc: blr  x8
c0: b    <epilogue>          ; 返回值从未被读取
```

**偏移/8 = 槽号**这一步不是猜的：同一跳转表里 `ldr x8,[x8,#0x910]` → 0x910/8 = **290**，
而 roster 已把 290 命名为 `kickSwapQueue`（`build-gop-display-dagu.py:209`）。交叉验证成立。
同一 dispatch 还调 305（bool true）与 316（bool false）。

**语义**：驱动/参考实现都**没有**给 306 命名（`gen-board-abi.py`、
`build-gop-legacy-display*.py`、`LegacyDisplayProbe.cpp` 均无）→ **未找到**。
能确定的只有：参数 `(this, void*, bool)`、**返回值被调用方忽略**。

### 7.3 实现

因为返回值被忽略，"答成功"与"什么都不做"对调用方等价，但**必须不再 panic**。
`backend_guard` 是 `noreturn`，从它返回会坠落进下一个函数——所以不能靠 guard 放行，
必须让 306 **不再是 LEAF**。两处协同改动：

1. `scripts/build-gop-display-dagu.py`：`named` 表加
   `306: 'virtual IOReturn opaque306(void *,bool);'`
   → 自动把它从 `NATIVE_LEGACY_LEAVES` 移除，并生成真实签名声明。
   生成结果已核对：`LEAF(211) LEAF(245) LEAF(246) LEAF(307) LEAF(338) LEAF(345)`（306 已消失）。
2. `patches/gop-display-slot306.patch`：加真实 override，打 `DAGU-SLOT: 306 arg=… enable=…`。

**guard 行为保留**：其余 6 个 leaf 仍 panic，重定位表里 `_native_legacy_backend_guard`
共 7 处（6 个 leaf + `registerService` 的 84），一处没少。

### 7.4 反汇编验证（`__ZN19NativeLegacyDisplay9opaque306EPvb`）

```
473c: adrp x19 ; 4740: ldr w8,[x19]      ; 计数器
4744: cmp  w8, #0x7                      ; 8 次上限
474c: mov  w8, w2 / 4750: stp x1,x8,[sp] ; 打 enable 与 arg
475c: bl   …                             ; 重定位 = ARM64_RELOC_BRANCH26 _IOLog（已核对 0x475c）
476c: mov  w0, #0x0                      ; kIOReturnSuccess
```
**该函数内没有** `bl _native_legacy_backend_guard`。

### 7.5 本轮产物（`verify-boot-artifacts: OK`）

| 产物 | sha256 |
|---|---|
| `kernel/kernel.macho` | `4e79e51ba5fe915f3d30fda3a33bf4c286bcda7154cc017730e4c21abb037e0d` |
| `payload/payload.img` | `3ae4f3951050e593a1cce2fa5c7afd8ad44071e509d02c0815693cda505849e4` |
| **`boot/boot.img`（可刷）** | **`33c228d72f9ffe47330f96619980a5911b2a3f19c20102bc5420e2cd561efd84`** |

`kernel_args` 仍未改动。

### 7.6 下一步判据

- 若出现 `DAGU-SLOT: 306 arg=… enable=1` 且**继续往下走** → 该槽通过，等下一个 tripwire 槽号。
- 若又 panic 在别的槽 → 同法处理（先反推 slot N 的调用点，再决定是否需要真实语义）。
- 若 `DAGU-FRAMEINFO: call` 之后没有任何新槽、且 swap 仍为 1 → 说明 306 不是"只是路过"，
  而是**需要真实语义**（那就要去找 slot 208 内部那个小型枚举的 0..6 分支到底在做什么）。
- **待验证**：`*mask` = e5 的 "transport" 这一映射是推断（值本身两者都是 0，无风险）。

---

## 8. 第四轮：枚举镜像（tripwire → 记录+返回成功）

### 8.1 目的

真机一次只暴露一个槽（306 → 211），逐轮推太慢。本轮把**剩余全部 6 个 leaf**
一次性改成"记录槽号 + 返回成功"，一次启动拿到合成器真正会碰到的整张槽表与**出现顺序**。

### 8.2 做法（三处协同，全部在 `UniXNU-dagu/`）

| 文件 | 改动 |
|---|---|
| `package/DaguDisplayGlue.cpp` | 新增 `native_legacy_backend_fallback(slot, display, caller)`：每槽最多 3 行、总计最多 60 行，打 `DAGU-SLOT: <槽号> arg=… caller=… -> Success (fallback)` |
| `patches/gop-display-enumerate.patch` | `LEAF(n)` 宏改为调 fallback 并 `return kIOReturnSuccess`；去掉 `noreturn`。另加 fallback 的 `extern "C"` 声明 |
| `scripts/build-gop-display-dagu.py` | roster 把抽象槽声明从 `__attribute__((noreturn)) void opaqueN()=0;` 改为 **`IOReturn opaqueN();`**，让返回值类型可被调用方读取；并把新 patch 加进 `BOARD_PATCHES` |

**关于"真实签名"**：6 个 leaf 逐个反推调用点成本高且易错。本轮统一给 **`IOReturn`**（arm64
返回寄存器 x0/w0，0 = success）——这是这些后端槽里最常见的返回类型（`supportedFrameInfo`、
`opaque306` 都已证实是 IOReturn），也是"最宽松假设"想要的语义。**这是一个显式假设，
不是查出来的**；若某个槽真实返回指针，返回 0 可能被当成失败/空指针，那会在日志里表现为
该槽之后立刻中断——本身也是信息。**待真机验证**。

`guard` 未被删除：`native_legacy_backend_guard` 仍是 `noreturn`，仍被 `registerService` 的
slot 84 前置检查使用。**回退本 patch 即恢复 tripwire**（找 306 和 211 就是靠它）。

### 8.3 反汇编验证

| 检查 | 结果 |
|---|---|
| `NATIVE_LEGACY_LEAVES` | `LEAF(211) LEAF(245) LEAF(246) LEAF(307) LEAF(338) LEAF(345)` |
| `virtual IOReturn opaque` 声明数 | 7（6 leaf + `opaque306(void*,bool)`） |
| `_native_legacy_backend_guard` 重定位 | **1**（只剩 `registerService` 的 84） |
| `_native_legacy_backend_fallback` 重定位 | **6**（每个 leaf 一个） |

`opaque211` 反汇编：

```
13d4: mov x1, x0        ; display
13d8: mov w0, #0xd3     ; 211
13dc: mov x2, x30       ; caller
13e0: bl  …             ; fallback
13e4: mov w0, #0x0      ; kIOReturnSuccess
13ec: ret
```

### 8.4 产物（`verify-boot-artifacts: OK`）

| 产物 | sha256 |
|---|---|
| `kernel/kernel.macho` | `aa0d1c54f8aaacb9447a0fa373d687dfdfcd823a00d199cf75af9b1a8f05ea04` |
| `payload/payload.img` | `062115597c90061078fcd1a07e7c2cd928ba56703b4bd45b43457126f64acb45` |
| **`boot/boot.img`（可刷）** | **`2a7284491f8e5fa7d7199ab4daf88c72ceea8f909292fae0561466cde2d65c47`** |

### 8.5 读法与回退

- 按日志顺序列出所有 `DAGU-SLOT:` 行 = 合成器真实触达顺序；`caller=` 可再用 §7.2 的
  符号化手法定位是谁在问。
- 若某槽反复刷（同槽 3 行即停）= 该槽被轮询，很可能**必须真实实现**。
- 若某槽只出现 1 次且后续无异常 = 可选通知，可长期返回成功。
- **收尾必做**：拿到全表后回退 `gop-display-enumerate.patch`（保留 frameinfo / slot306 两个），
  恢复 tripwire 作为回归探针。

---

## 9. 第五轮：slot 211 的真实签名（返回 void，靠副作用）

### 9.1 枚举轮的真机结论

```
进程 149  panic 0  SB 崩 0  accepted=4        ← swap 从 1 涨到 4
DAGU-SLOT: 306 … -> Success (unverified)
DAGU-SLOT: 211 arg=0x… caller=0xfffffff0057a0b1c -> Success (fallback)
245 / 246 / 307 / 338 / 345 一次都没被调用
```

→ 合成器**不需要**那四个；**只有 211 是必经之路**。
（注意：日志里的 `arg=` 是 `this`（LEAF 宏传的是 display），**不是**调用方的 x1/x2，
标注有误导，本轮已改成真实签名并直接打 `buffer`。）

### 9.2 定位：211 的调用点与真实签名

`caller=0xfffffff0057a0b1c` 符号化：镜像符号表内该区间**没有任何符号**
（`opaqueN` 这些名字是**我们编译时**按 roster 生成的，苹果家族文本本身无符号），
所以只能结构反推。按 §7.2 的手法反汇编（`__PLK_TEXT_EXEC` → 抽字节 → 转 ELF → `--adjust-vma`）：

```
fffffff0057a0b00: ldr x0, [sp,#0x18]      ; this
fffffff0057a0b04: ldr w1, [sp,#0x14]      ; uint32_t
fffffff0057a0b08: ldr x2, [sp,#0x8]       ; 指针
fffffff0057a0b0c: ldr w3, [sp,#0x4]       ; uint32_t
fffffff0057a0b10: ldr x8, [x0]            ; vptr
fffffff0057a0b14: ldr x8, [x8,#0x698]     ; 0x698/8 = 211  ✅
fffffff0057a0b18: blr x8
fffffff0057a0b1c: ldp x29,x30,[sp,#0x50]  ; ← 记录的返回地址
fffffff0057a0b20: add sp,sp,#0x60
fffffff0057a0b24: ret                     ; **返回值被丢弃，外层函数是 void**
```

**结论：211 的真实签名是 `void (uint32_t, void *, uint32_t)`，返回 void，靠副作用。**
上一轮给它 `IOReturn` 是错的形状——它卡住不是因为没有返回值，而是因为**我们什么都没写**。

### 9.3 语义链（三方证据指向同一处）

| 来源 | 内容 |
|---|---|
| `docs/porting/display.md:65-68` | "The family's **`create_default_fb_surface()`** slot **returns void**; its **residual return register is not an object pointer**." —— 与上面的 void 调用完全一致，且直接警告别去读返回值 |
| `docs/.vitepress/device-records/e5.toml:592` | "…**slot 211 selector 3** reached, both soft-guarded" —— 另一块板走过同一趟 walk（306 → 211），并把 211 记成 **selector 3** |
| `e5.toml:443`（R279） | "original **selector 3** fails with **No Default FB Surface found**" —— selector 3 的失败特征就是"没有默认 FB surface" |
| `refs/UniXNU-sheng/scripts/gen-board-abi.py:355` | 家族实例偏移：**`'surface_root': 0x2100`、`'default_surface': 0x2118`** |

→ 211 的职责 = **把默认 FB surface 装进家族实例 `+0x2118`**（用 `+0x2100` 的 IOSurfaceRoot 造）。
sheng 不实现它（roster 里是 `=0` / LEAVES），因为 sheng 保留了**苹果原始实现**。

### 9.4 本轮实现（真实签名 + 探测，尚未写入 surface）

`sdk` 侧的 `installDefaultSurface` 在驱动里**只有调用点没有定义**
（`NativeLegacyDisplay.cpp:1011-1013`，`NATIVE_LEGACY_DEFAULT_SURFACE` 未开启），
所以本板**没有任何默认 surface 机制**。

`patches/gop-display-slot211.patch`：

- 签名改成 `void opaque211(uint32_t request, void *buffer, uint32_t length)`。
- 从 `this+0x2100` / `this+0x2118` 各读一个指针并打印 →
  **一次刷机就能回答"家族到底有没有默认 surface / 有没有 root"**。
- 把调用方传入的 `buffer` 前 8 字节 dump 出来 →
  回答"它到底想要什么数据"。
- **不写入 `+0x2118`**：不是我们造的 surface，家族稍后 release 会泄漏/崩溃。

### 9.5 反汇编验证

| 检查 | 结果 |
|---|---|
| `NATIVE_LEGACY_LEAVES` | `LEAF(245) LEAF(246) LEAF(307) LEAF(338) LEAF(345)`（211 已移出） |
| roster 声明 | `virtual void opaque211(uint32_t,void *,uint32_t);`（void，不是 IOReturn） |
| `_native_legacy_backend_fallback` 重定位 | **5**（剩 5 个 leaf） |
| `_IOLog` 重定位 | 4（frameinfo 1 + 306 1 + **211 2**） |
| `opaque211` 反汇编 | `cmp w8,#0x3`（4 次上限）、**`ldr x8,[x0,#0x2118]`**、**`ldr x9,[x0,#0x2100]`**、`stp x9,x8,[sp,#0x18]` |

### 9.6 产物（`verify-boot-artifacts: OK`）

| 产物 | sha256 |
|---|---|
| `kernel/kernel.macho` | `5bea6024043804393a95bc78bf6cfff1ddb3cd7d403bfa713d3248343e41583b` |
| `payload/payload.img` | `ffc6444c72809c1df6f6526e00463ebb14dcf64c3d4099ce21dbbca0e926bd03` |
| **`boot/boot.img`（可刷）** | **`ec247afe931f16fad7766a5d0296edbd3edd5fb6f33ace40dcf09e048a69ef7d`** |

### 9.7 下一轮判据

读这三行：

```
DAGU-SLOT: 211 request=A buffer=P length=L surface_root=R default_surface=S
DAGU-SLOT: 211 buffer=xx xx xx xx xx xx xx xx
```

- `S = 0x0` → 家族**没有**默认 surface，与我们"没有 installDefaultSurface"一致 ⇒
  下一轮必须真正造一个（用 `R` 这个 IOSurfaceRoot，或走 original IOSurfaceRoot factory），
  写进 `+0x2118`。这就是 `create_default_fb_surface` 的正解。
- `S != 0` → 家族已经有 surface，那 211 要的不是"造"而是"换/更新"，语义另议。
- `request` / `length` 的值决定这块 buffer 的结构（候选：`{类型, 尺寸}` 或一个 out 结构）。
- `buffer=` 那 8 字节若是全 0 ⇒ 调用方给的是**输出缓冲区**，我们应当往里写。

---

## 10. 第六轮：211 的 data abort —— 是我读越界，不是用户指针

### 10.1 归因（精确到指令）

真机：`Kernel data abort. at pc 0xfffffff00bfcfa84, lr 0xfffffff0057a0b1c`

用 `llvm-nm kernel.macho` 找包含 pc 的符号：

```
pc - symbol = 0x2c
符号 = __ZN19NativeLegacyDisplay9opaque211EjPvj
```

上一版 `opaque211` 的 `+0x2c` 正是 **`ldr x8,[x0,#0x2118]`**。

**根因**：`static_assert(sizeof(IOMobileFramebufferLegacy)==0x18a0)`（roster:247）。
`0x2100`/`0x2118` 出自 `gen-board-abi.py:355`，那是**另一个类版本**的偏移；
在本板上分别越界 **0x860 / 0x878** 字节 → 直接踩进未映射页。

**教训（要长期记住）**：跨版本搬实例偏移前，先和本板自己的 instance extent 对一遍——
那个数字一直印在 roster 里（`0x18a0`），我不是没有它，是没用它。

### 10.2 本轮修法：只读"绝对安全"的东西

- 删掉调用方 `buffer` 的 dump（该调用点不区分用户/内核地址；
  内核直接解引用用户指针是**另一条** data abort 路径）。
- 删掉 `+0x2100`/`+0x2118` 两个越界读。
- 只读 `this+0` 取 vptr —— **在 0x18a0 之内**，而且调用方刚刚用 `ldr x8,[x0]` 证明它已映射。
- 打印 `request` / `buffer` / `length` / `display` / `vptr` 五个**寄存器值**，不可能 abort。

`DAGU-SLOT: 211 request=%u buffer=%p length=%u display=%p vptr=%p void-side-effect`

### 10.3 反汇编验证

```
13e4: cmp  w8,#0x3        ; 4 次上限
13ec: ldr  x8,[x0]        ; ★ 唯一的内存读，且在对象内
13f0: stp  x0,x8,[sp,#0x18]
13f4: stp  x2,x3,[sp,#0x8]
13f8: str  x1,[sp]
1404: bl   …              ; _IOLog
```
**没有**任何 `ldr x?,[x0,#0x21xx]`。patch 里也确认没有 `this+0x…` 形式的指针运算
（`grep -c` = 0，两个偏移只出现在注释里解释为何删除）。

### 10.4 产物（`verify-boot-artifacts: OK`）

| 产物 | sha256 |
|---|---|
| `kernel/kernel.macho` | `bf7ed534c03a1486ced6fcd66c29a499d6d7528d4512145bb57b92a24d079211` |
| `payload/payload.img` | `5095338a2c827f14f9356a41eadec55ba6029474ab9b461983c7585d1dae51bd` |
| **`boot/boot.img`（可刷）** | **`d2f140fcbf53280ceb58b3bd4cb5831b638829c8267cc09d55c8f80df987963a`** |

### 10.5 仍未解决

211 的真实语义仍然未知，且**不能**再用"猜偏移"的方式去找：
本类实例只有 0x18a0，家族把默认 surface 存在哪里，要么从
`IOMobileFramebufferLegacy` 的 **accessor 方法**（已绑定 180 个）里找，要么靠
`request`/`length` 的实参值反推。**下一次刷机先拿那 5 个寄存器值**，再决定。

---

## 11. 第七轮：dump 211 拿到的结构

### 11.1 真机数据（本轮输入）

```
DAGU-SLOT: 211 request=3 buffer=0xfffffff58a3d7ba8 length=0
           display=0xfffffff58a05e000 vptr=0xfffffff007229978 void-side-effect
DAGU-SWAP: validate=1/2/3 accepted=1, transfer=1/2 status=0x0 bytes=16384000
进程 149, panic 0, accepted=4
```

判读：
- **`request=3`** 与 `e5.toml:592` 的 "slot 211 **selector 3**" 对上 ⇒ 语义身份确认。
- **`buffer=0xfffffff58a3d7ba8` 是内核指针**（与 `display=0xfffffff58a05e000` 同一 slide、同一
  内核半区），**不是用户指针** ⇒ dump 它是内核读，安全等级与上一轮那次越界读不同。
- **`length=0`** ⇒ 这个指针**不是字节缓冲**，而是一个**待填充的结构体**。
  这正是官方文档描述的适配器契约：家族把结构交给你，你把 surface 填进去。
- `transfer` 已在反复执行（每次 16384000 = 整屏），说明**呈现链路本身是通的**，
  缺的是"默认 surface 这层所有权交接"。

### 11.2 本轮改动：带两道闸的 dump（只观测，不写）

`patches/gop-display-slot211.patch` 重写为：

```cpp
const uintptr_t address=(uintptr_t)buffer;
if(calls==0 && address>=0xfffffff000000000ULL && (address&7)==0) {
    for(unsigned index=0;index<16;index++) {
        uint64_t word=0;
        memcpy(&word,(const unsigned char *)buffer+index*8,sizeof(word));
        IOLog("DAGU-211: +0x%03x=0x%llx\n",index*8,(unsigned long long)word);
    }
}
```

三道闸的作用：
1. `address>=0xfffffff000000000ULL` —— 只走**内核半区**，用户指针一律跳过；
2. `(address&7)==0` —— 只走 8 字节对齐地址；
3. `calls==0` —— **只 dump 第一次**，万一仍然 abort 也只崩一次在一处，不会刷屏。

**不写任何东西进 buffer**：还没看布局，写错比不写更贵。

### 11.3 反汇编验证（三道闸都在）

```
13e8: cmp  w8,#0x3                 ; 调用上限
1414: tst  x19,#0x7                ; ★ 对齐闸
1418: b.ne <skip>
141c: mov  x9,#-0x1000000000       ; 0xfffffff000000000
1420: cmp  x19,x9
1424: b.lo <skip>                  ; ★ 内核半区闸
1428: cbnz w8,<skip>               ; ★ 仅首次
142c: ldr  x8,[x19]                ; 真正的结构读
1430: stp  xzr,x8,[sp]             ; index*8 = 0
1440: bl   …                       ; _IOLog (DAGU-211: +0x000=)
```

### 11.4 产物（`verify-boot-artifacts: OK`）

| 产物 | sha256 |
|---|---|
| `kernel/kernel.macho` | `dce33a548c5e595c80cb0671908e949713f969e8b5215029f68c2334bcdc8832` |
| `payload/payload.img` | `efe57590b9843f481b7ec9bbe533f2c5dc9f1ddcafcce15270b05723664992df` |
| **`boot/boot.img`（可刷）** | **`e001f7582fa9f2d9b913bbdd7055bdbf4df7e87865115dab9b10770f86493a16`** |

### 11.5 拿到 dump 后怎么读

- **全 0 的 8 字节槽** = 最可能的"等待写入的 surface 指针"位置。
- 若 `+0x000`/`+0x008` 是 `IOSurface*` 形态（指向我们已知 metaclass `0xfffffff006aea9f8` 的
  对象）且为 0 ⇒ 这就是要填的字段。
- 若某槽像指针但指向内核半区且非 0 ⇒ 家族已有部分状态，先别覆盖。
- `request=3` 可能表示"第 3 种查询"，结构里可能还有 `request`/`length` 的镜像字段，
  交叉比对有助于确认布局。

### 11.6 下一轮（③ 造 surface）的候选路线

1. `OSMetaClass::getMetaClassWithName("IOSurface")` + `alloc`（P1 对
   `IOMobileFramebufferLegacy` 用过 `allocClassWithName`，路子通）——先只验证**能否造出对象**，
   不写进 buffer。
2. 若能造出，再填 `+0x58/+0x60/+0x68/+0x80/+0x90` 与我们扫描输出一致的几何/格式。
3. **最后**才把指针写进 dump 找到的那个槽。

---

## 12. 第八轮：把合成器自己的 surface 写进 `+0x00`

### 12.1 真机 dump（本轮输入）

```
DAGU-211: +0x000=0x0                 ← 唯一的空首字
          +0x008=0xfffffff464b045b8  +0x010=0xfffffff54aed5880
          +0x018 … +0x068 = 0（11 个空槽）
          +0x070=0x100000000 (=1,0)  +0x078=0
swap 请求里 surface=0xfffffff3bee12428（+0x30 = IOBufferMemoryDescriptor，
+0x58/0x60/0x68/0x80 = 1600/2560/6400/BGRA）——**一个现成且完全合格的默认 surface**。
```

→ **不需要造 surface**。合成器每次 swap 交过来的那个就是对的。

### 12.2 改动（两处，都不新增分配）

1. `package/DaguDisplayGlue.cpp`：`native_legacy_swap_validation_observed()` 本来就收得到
   `surface`，顺手缓存到 `gLastSwapSurface`；新增 `native_legacy_default_surface_candidate()`
   把它交出去。**组件侧不需要任何改动**就能拿到这个值。
2. `patches/gop-display-slot211.patch`：三道 dump 闸之后，
   - `+0x00` 已经是非 0 → 只在日志里说 `already …`，**不覆盖**；
   - 缓存为空（211 比第一次 swap 更早）→ `no surface yet`，**不写**；
   - 否则把 candidate 写进 `+0x00`，打 `DAGU-211: wrote surface=… -> +0x00`。

写入范围刻意最小：**一个字、仅首次调用、只写设备显示为空的那个槽**，别的字段一概不碰。

### 12.3 反汇编验证（写入路径）

```
1570: bl   …                                  ; native_legacy_default_surface_candidate
1574: cbz  x0, 0x1590                         ; 空 → "no surface yet"
1578: ldr  x8, [x19]                          ; first = *(u64*)buffer
157c: cbz  x8, 0x159c                         ; first==0 → 写入分支
1580: str  x8, [sp] / b …                     ; 非 0 → "already …"
159c: str  x0, [x19]                          ; ★ 写入 buffer+0x00
15a0: str  x0, [sp]
15ac: bl   …                                  ; "wrote surface=… -> +0x00"
```

### 12.4 产物（`verify-boot-artifacts: OK`）

| 产物 | sha256 |
|---|---|
| `kernel/kernel.macho` | `11597ff25dd0863bbe214f3a96b938ca6c152c8bc9cba05298939e35b1129d97` |
| `payload/payload.img` | `8cd81c5ac8365bc83e300814a6b29cc2a78e11399076e6f19c3774e94a5c962f` |
| **`boot/boot.img`（可刷）** | **`e5bbc48db0c5d3b8258f1f412f2189f7a7f35f302b3aed13624e3b4927aa0266`** |

### 12.5 结果怎么读

- `DAGU-211: wrote surface=0x… -> +0x00` 出现 + **出桌面 / accepted 大涨** ⇒ `+0x00` 是对的槽，收工。
- 出现但**行为变化很小** ⇒ 位置不对；按 `+0x018`、`+0x020`、`+0x078` 依次单点试验（结构体内、当前全 0）。
- `no surface yet` ⇒ 211 比第一次 swap 更早，需要在 swap 之后再触发一次（或缓存跨调用保留）。
- **崩** ⇒ 说明家族对 `+0x00` 的语义不是"surface 指针"（例如它其实是个 tag/尺寸），
  那就先只保留 dump、把写入撤掉。

---

## 13. 第九轮：能不能从内核侧 alloc 出 IOSurface（只验证）

### 13.1 顺序问题定案

真机：`DAGU-211: no surface yet (no accepted swap has arrived)`

⇒ **211 在第一次 swap 之前就被调用**，默认 surface 是"初始画面"，
**必须先于任何 swap 存在**。借合成器的 surface 这条路彻底作废，必须自己造。
与 `porting/display.md:65-68`（"适配器通过 IOSurfaceRoot 工厂**提供**默认 surface"）一致。

### 13.2 本轮只回答一个问题：class 机制给不给 IOSurface

`package/DaguDisplayGlue.cpp` 新增 `daguSurfaceFactoryProbe()`，**一次性**，
挂在 `native_legacy_gop_mapping_observed()` 里 —— 选这个点是因为启动日志显示它在
`P4: iosurface ... found=1 root=0xfffffff825018800` **之后**执行，IOSurface 已加载。

```c
OSObject *surface = OSMetaClass::allocClassWithName("IOSurface");
```
- 成功 → 打 `DAGU-IOSURF: alloc=%p name=… classSize=0x… (not init, leaked)`，
  再 dump `+0x30` 起 16 个字（fresh IOKit 对象是清零的，这就是 **pre-init 形状**）。
- 失败 → 打 `DAGU-IOSURF: allocClassWithName(IOSurface) -> nullptr`。

**故意不 release**：`init` 没跑过的对象上调用 `free()` 不安全；每次启动泄漏一个对象是探针的代价。
**没有接进 211**。

### 13.3 反汇编/符号验证

| 检查 | 结果 |
|---|---|
| 归档内导入 | `__ZN11OSMetaClass18allocClassWithNameEPKc`（undefined，证明有调用） |
| 重定位 | `ARM64_RELOC_BRANCH26 __ZN11OSMetaClass18allocClassWithNameEPKc` |
| 内核内实符号 | `fffffff00be698bc S __ZN11OSMetaClass18allocClassWithNameEPKc` |

注：`allocClassWithName` 有三个重载（`OSString`/`OSSymbol`/`char const*`），
我们用的 `char const*` 那个**在内核里确实存在**（已按精确符号名核对），不是被误解析到别的重载。

### 13.4 产物（`verify-boot-artifacts: OK`）

| 产物 | sha256 |
|---|---|
| `kernel/kernel.macho` | `5cc1d9b5b3152af17eb0d9f4e04604a38cf2a3404cccd17047db2f10600704ad` |
| `payload/payload.img` | `6bd1f1a054eb4d76285aec10c5b99fb8f8c34a4d5ff7502459a002c18d721efe` |
| **`boot/boot.img`（可刷）** | **`34bc57c9697ab4164252ab37a375edd374bce28b88816b492e1a81a8b12615fb`** |

### 13.5 下一步分支

- `alloc=0x…` 非空 ⇒ 能造。接着找 `initWith…` / `IOSurfaceRoot` 的创建入口，
  按 dump 出来的 pre-init 形状反推要填哪些字段。
- `-> nullptr` ⇒ 内核侧无法直接 alloc（类未注册或不许这样造），
  改走 `IOSurfaceRoot` 服务的内核侧创建方法，或让用户态造好再交给我们。

---

## 14. 第十轮：211 的调用次数 + IOSurface 能不能自己 init（②的否定结论）

### 14.1 ① 去掉 once 门限，把"借 surface"这条路走完

`patches/gop-display-slot211.patch` 重写：

- **不再只打第一次**：`call=1..N`，上限 20 行，每行带 `cache=%p` ——
  直接回答"这次调用时到底有没有真实 surface"。
- **写入条件从 `calls==0` 改成 `writes==0`**：只要某次调用时 cache 非空、且 `+0x00` 仍为 0，
  就写一次。这样"第一次 swap 之后的那次调用"会自动命中，**完全绕开 init**。
- 若 211 只被调用一次（且那次在任何 swap 之前）⇒ 什么都不会写，本构建退化为纯测量。

反汇编：`1438: cmp w8,#0x13`（=19，即 20 行上限，不再是 1）、写入 `1490: str x20,[x19]`
由 `writes` 保护而不是 `calls`。

### 14.2 ② 的否定结论：IOSurface **没有自定义 `init`**

用真 surface 的 vtable（`0xfffffff005d3a808`）取前 24 槽，并把落在内核 libkern 的槽符号化：

| 槽 | 目标 | 含义 |
|---|---|---|
| 6 | `OSObject::serialize(OSSerialize*) const` | 继承 |
| 8 | `OSMetaClassBase::isEqualTo(...) const` | 继承 |
| 12 | `OSObject::Dispatch(IORPC)` | 继承 |
| **13** | **`OSObject::init()`** | **继承的 libkern 版 —— IOSurface 没有覆盖它** |
| 21/22/23 | `OSMetaClass::release/getRetainCount/retain` | 继承 |

槽 0-5、7、9-11、14、15 指向 kext 自己的代码（`0xfffffff004b9xxxx`，dtor/free/taggedRetain 等）。

⇒ **`allocClassWithName("IOSurface")` 之后再调 `init()` 只会跑到 `OSObject::init`，
不会把对象变成可用的 surface。** 内核侧要造可用 surface，只能走 `IOSurfaceRoot` 的工厂
（`IOSurface::init` 这条路不存在，不必再试）。
附带一条：内核镜像里**没有任何 `IOSurface`/`IOSurfaceRoot` 符号**（与家族同），
所以工厂入口也只能按结构/内容锚点找，不能按符号名。

**若 ① 就能出桌面，② 作废。**

### 14.3 产物（`verify-boot-artifacts: OK`）

| 产物 | sha256 |
|---|---|
| `kernel/kernel.macho` | `03359dd5303a68ce0afc8fb834c5db9d3bd35220adc2a2ccb8766009a8841d8c` |
| `payload/payload.img` | `de0e47f9bb77c36f6d53afd95b01e19652967ce6ec4541f553e8b868f8a856e4` |
| **`boot/boot.img`（可刷）** | **`3e457ccdbb92298c9fab15a3fef5dfef70eae88ab64f25018cf140b36f3d67d1`** |

### 14.4 读法

- `call=1 cache=0x0` 之后**没有** `call=2` ⇒ 211 只在 swap 前调一次，借 surface 不可能，
  必须自己做工厂（回到 ②/IOSurfaceRoot）。
- 出现 `call=2`/`call=3` 且其中某行 `cache=0x…` 非空 ⇒ 写入应该发生，
  看 `DAGU-211: wrote surface=… -> +0x00 on call N`。











# package/Media/Video — 视频硬件编解码计划与进度（Living）

> 这是**计划与进度**的唯一权威文档；架构、契约、寄存器、判据见 [`ARCHITECTURE.md`](ARCHITECTURE.md)。
> 规则：每次推进**就地修订**对应小节，并在 §9 变更记录留一行；**不要只在文末追加**。
> 时间基准：北京时间。最近更新：**2026-12-13**（**M1 + M1.5 收官：v136 128×128、v137 1920×1080 均 bit-exact 真机 PASS**）。
>
> 目录归属：本包位于统一媒体目录 **`package/Media/Video/`**（同层 `package/Media/Audio/`，暂无 `Camera/`）。
> 旧路径 `package/Video/` 已作废，文档/脚本中一律不再使用。

---

## §0 一句话现状

**M0（协议/ABI/DT/文档）、M1（128×128 H.264 I_PCM）与 M1.5（1920×1080 真实码流 + scatter-gather SMMU）全部真机实证通过；M2（`AppleD5500` IOKit 服务）是下一焦点。**

1. **3,991 项宿主机单测全绿**（6 套件：`test_iris2_hfi` / `test_iris2_buffer_calc` / `test_d5500_annexb` / `test_iris2_hw_bringup` / `test_iris2_session` / `test_selftest_1080p`，0 告警，0 静态构造器）；
2. `scripts/dagu/dagu-media-video.py` 产出 `libDaguVideo.a`（784,880 B，10 成员）并强符号链接进 `kernel.macho`
   （`fdb0ed1d…`，+104 KiB，0 告警）；`dagu-video` 默认 0（开机零侵入），USB CDC `video.*` 命令就位；
3. **固件已入库**：`firmware/` 13 段 `venus.mdt` + `venus.b00..b10, b19`，合计 **946,028 B**，`.gitignore` 全量护栏；
4. **v129 真机实测**：`video.bringup` 323 ms 打通 GDSC（`mvs0c→mvs0`）→ `apps_smmu@15000000` **CB=71（SID `0x2100`）**
   → PAS 9 → `Device-nGnRnE` 非缓存 HFI 队列 → GIC **INTID 206** → `SYS_INIT_DONE`（2 ms，`err=0, props=77`）
   → 真实固件版本号 `VIDEO.VPU.1.0-00113-PROD-1` → `SESSION_INIT_DONE sid=1 err=0`。

5. **v136 / v137 真机实证**：128×128 I_PCM 与 1920×1080 真实码流双双 `SELFTEST PASS`，NV12 输出与宿主 `ffmpeg`
   逐字节一致（bit-exact），1080p 走 `kIOMemoryPageable` 散页 + `Iris2Smmu::MapScatter`，背靠背零泄漏（详见 §2.2）。

**M1 收口数据（真机实证）**：

- **v136 → 128×128**：H.264 I_PCM `SELFTEST PASS`，`y_crc=0x8793c1c7` / `uv_crc=0x68a14dc6`（与 `ffmpeg` bit-exact），
  `252 ms`，`0` fault / `0` timeout。
- **v137 → 1920×1080**：真实压缩 H.264 Constrained Baseline Level 4.0（`7,070 B`，SMPTE bars）经
  `kIOMemoryPageable` + `Iris2Smmu::MapScatter`（1 GiB L3、批量 cache clean、IOVA 复用）：
  `SELFTEST PASS`，`y_crc=0xe2eeaa67`（`2,073,600/2,073,600`）、`uv_crc=0xb0d6c6a4`（`1,036,800/1,036,800`），
  `reason="ok (bit-exact)"`、`520 ms`、`last_err=0x0`、`irq 20/20`，`Stop -> ReleaseResources -> CloseSession` 干净收尾，
  128×128 与 1080p 背靠背零泄漏。

**下一步 = M2（`AppleD5500` IOKit 服务）。** M2 与 M4 的 21H461 静态规格均已定稿，无黑盒：
[`_work/modules/video/m2-apple-d5500-spec.md`](../../../_work/modules/video/m2-apple-d5500-spec.md)、
[`_work/modules/video/m4-iosurface-nv12-spec.md`](../../../_work/modules/video/m4-iosurface-nv12-spec.md)。

| 里程碑 | 内容 | 状态 |
|---|---|---|
| **M0** | 架构文档 + 设备树骨架 + 固件入库护栏 + host 契约 | ✅ **2026-12-13 完成** |
| **M1** | 电源/GDSC + PAS 9 + `apps_smmu` SID `0x2100` + IRIS2 `SYS_INIT` + 128×128 H.264 I_PCM 自测 + XNU 集成 | ✅ **完成（真机实证，v136 bit-exact）** |
| **M1.5** | 1920×1080 真实码流 + `kIOMemoryPageable` 散页 + `Iris2Smmu::MapScatter`（1 GiB L3 / 批量 clean / IOVA 复用） | ✅ **完成（真机实证，v137 bit-exact）** |
| **M2** | `AppleD5500` / `AppleD5500UserClient` IOKit 服务 + `HEVCSupported` + `IOSurface` 写回/seed | ⬜ **下一焦点（spec 已定稿）** |
| **M3** | 解码会话：H.264 首帧、HEVC 首帧、DPB 行为、SMMU stage-1 | ⬜ |
| **M4** | NV12 → `IOSurface`（seed 递增 + `dc civac`）→ `dpu-scanout=2` 上屏 | ⬜ |
| **M4.5** | 10-bit HDR（P010 `x420`）/ UBWC 评估 / 长稳与错误恢复 | ⬜ 可选 |
| **M5** | 硬件编码：`VtParavirt`（`AppleVideoToolboxParavirtualizationDriver`）优先；VP9 可选 | ⬜ |

---

## §1 固件（已解决 ✅）

| 项 | 值 |
|---|---|
| 落点 | `package/Media/Video/firmware/` |
| 组成 | `venus.mdt` + `venus.b00 … venus.b10` + `venus.b19` ⇒ **13 段，946,028 B** |
| 来源 | 本机（22081281AC / dagu）stock `vendor` 分区 `/vendor/firmware/`，或 `vendor_boot` ramdisk |
| 登记 | `proprietary-files.txt`（`.mdt` / 段文件；若存在 `.mbn` 也登记） |
| 嵌入方式 | `scripts/dagu/dagu-media-video.py` 自动扫描 `.mdt+.bNN` 或单文件 `.mbn` 生成 `DaguVideoFirmwareBlob.S`（`g_dagu_video_fw_segments[]` / `g_dagu_video_fw_segment_count`，无固件时自动生成空表） |
| 护栏 | `firmware/.gitignore`（`*` 全忽略 + 白名单 `README.md` / `.gitignore`） |

**为什么不能借用别的 SM8250 机型**：PAS 镜像是逐机型签名的。
`PAS_AUTH_AND_RESET` 对签名不符的镜像**失败关闭**，表现是 SCM 静默返回 `-EINVAL`，Venus 侧寄存器**毫无进展**
——很容易被误判成"寄存器写错了"，然后白查一天。

**入库自检**（已实测通过，仍应在每次刷机后重跑）：

```sh
git -C <repo> status --short package/Media/Video/firmware      # 必须为空
git -C <repo> check-ignore -v package/Media/Video/firmware/venus.mdt   # 必须命中
```

`.gitignore` 已实测：`venus.mdt` / `venus.b00` / `venus.b01` / `venus.mbn` / `venus.elf` / `venus.bin`
全部 IGNORED，`README.md` / `.gitignore` 保持 TRACKED。

---

## §2 里程碑与可判读日志判据

判据的设计原则：**每一行日志要么能被"通过/不通过"直接判定，要么能把故障方向钉到一个子系统**。
不允许"打了一堆数字让人自己猜"。

### 2.1 M0 — 文档 + 设备树 + 护栏 ✅（2026-12-13）

| # | 交付 | 验证 |
|---|---|---|
| 1 | `ARCHITECTURE.md`（链路 / 契约 / 硬件 / 数据通路 / 判据） | 引用全部可复核（`fdt:line` + `vidc/*.c:line` + 本仓 `file:line`） |
| 2 | `PLAN.md`（本文件） | — |
| 3 | `firmware/.gitignore` + `README.md` | `git check-ignore` 逐文件实测 |
| 4 | `dts/dagu.dts` 视频骨架（4 节点，全 disabled） | `dtc` 1.8.1 **零告警**；产物 diff **纯新增**（+135 行，0 删改） |
| 5 | `_work/modules/media/` 设计文档 + `_work/index.md` 登记 | 交叉引用双向可达 |

### 2.2 M1 / M1.5 — 固件 + PAS 9 + ucregion + 真机自测 ✅

**已完成（v129 真机实测，判据行见下）**：

1. `firmware/` 13 段固件入库 + `.incbin` 嵌入符号；
2. 上电序列：**总线投票 → `mvs0c_gdsc`(`0xabf0bf8`) → `mvs0_gdsc`(`0xabf0d18`)
   → AXI 复位 assert/deassert → 时钟使能选频**（顺序不可换，见架构 §2.2）；实现于 `core/Iris2Power.*`；
3. SCM 三连：`PAS_INIT_IMAGE(9)` → `PAS_MEM_SETUP(9, 0x86e00000, len)` → `PAS_AUTH_AND_RESET(9)`
   （`core/Iris2Pas.*`，兼容 split `.mdt+.bXX` 与单文件 `.mbn`）；
4. `CTRL_INIT(0x0A0048) = bit0`，轮询 `CTRL_STATUS(0x0A004C)` 的 `PC_READY(0x100)`；
5. `ucregion` 分配（1 MiB 对齐、**`Device-nGnRnE` 非缓存**）+ 写 `UC_REGION_ADDR(0x64) / SIZE(0x68) /
   QTBL_ADDR(0x54) / QTBL_INFO(0x50)=1`，**逐个回读**；
6. 中断：`H2XSOFTINTEN(0xA0148)=1`、`X2RPMh(0xA0168)=0`、`WRAPPER_INTR_MASK(0xB0010)`
   清 `A2HCPU(0x4)|A2HWD(0x8)`；接 GIC **INTID 206**（level-high）；
7. `apps_smmu@15000000` 私有 translating CB = **71**，SID `0x2100` 掩码 `0x400`（`core/Iris2Smmu.*`）。

**通过判据（真机已达成）**：

```
venus gdsc: mvs0c=on mvs0=on order=ok
venus pas: init=0 setup=0 auth=0 pc_ready=1 ms=<n>          ← 三个 rc 全 0 且 pc_ready=1
venus ucregion: base=0x… size=0x… qtbl=0x1 align=1m readback=ok
venus irq: attached=206 masked=1
venus smmu: sid=0x2100 cb=71 fault=0
venus hfi: sys_init=0 err=0 props=77 ms=2 version="…VIDEO.VPU.1.0-00113-PROD-1…"
venus sess: id=1 SESSION_INIT_DONE err=0
```

实测数据点：整链 **323 ms**；`SYS_INIT_DONE` **2 ms**，`props=77`；
固件版本串形如 `"14:VIDEO.VPU.1.0-00113-PROD-1 … :CRM"`；`SESSION_INIT_DONE sid=1`。

#### v130 协议差异清单（已全部修复，保留为"现象 → 方向"对照）

`video.selftest` 曾在 `ConfigureDecode()` 阶段定位到 **5 处协议差异 + 3 项观测增强**，
v130 已全部修完；下表保留价值在于每一行仍能直接定位故障方向：

| # | 事项 | 依据 / 现象 |
|---|---|---|
| V1 | 自测流改 **128×128**；硬编码最小分辨率 **96×96** 闸门 | 原 64×64 触发 `error 0x1008` |
| V2 | `FRAME_SIZE` 属性作用于 **`HFI_BUFFER_INPUT`**（不是 OUTPUT） | `msm_vdec.c` 对齐 |
| V3 | **split-mode DPB**：`HFI_BUFFER_OUTPUT` 只接受 **`NV12_UBWC`**；线性 `NV12` 走 **`OUTPUT2`** + `VDEC_MULTI_STREAM` | 单 `OUTPUT` 发线性 NV12 被拒 |
| V4 | **删掉编码器专用的 `CONFIG_FRAME_RATE`** | 解码器不发 |
| V5 | **不发 `GET_PROPERTY(BUFFER_REQUIREMENTS)`**（触发 `SYS_ERROR 0xdeadbead`）；改由 Host 侧计算内部 `SCRATCH` / `SCRATCH_1` / `PERSIST_1` | 新增 `core/Iris2BufferCalc.h` |
| V6 | 解析并打印 `SYS_INIT_DONE` 的 **`dec_codecs` / `enc_codecs`** 位图 | 能力自证，替代"猜支持" |
| V7 | `SYS_ERROR` 时 **dump SFR**（`SFR_ADDR` + 固定长度窗口） | 事后定位唯一证据源 |
| V8 | 首帧判据：输出真实非零像素帧，`fault=0`、`wd=0` | 见下方判据 |

**失败判据 → 方向**（M1 需要背下来的表）：

| 现象 | 方向 |
|---|---|
| `CTRL_STATUS & 0xfe == 0x4` | **ucregion 配错**（地址未 1 MiB 对齐 / size 太小 / `QTBL_INFO != 1`），**不是**队列内容问题 |
| `PAS_*` 返回 `-EINVAL` 且 Venus 寄存器零进展 | 固件签名不符（借了别的机型）/ 镜像损坏 |
| `mvs0` 上电后 `videocc` 读回全 `0` | GDSC 顺序搞反（先 `mvs0` 后 `mvs0c`）或 `core_clk` 未使能 |
| 中断 count 涨但 ack 不涨 | 应答写错：必须写 `CPU_CS_A2HSOFTINTCLR(0x0A001C)=1`，**不是**清 STATUS |
| `SYS_ERROR 0xdeadbead` 紧跟 `BUFFER_REQUIREMENTS` | 走了 V5 老路：IRIS2 内部缓冲必须 Host 侧算 |
| `error 0x1008` 于 `ConfigureDecode` | 分辨率低于 96×96（V1） |

#### v136 / v137 真机结果（M1 / M1.5 收口，2026-12-13）

| 项 | v136（128×128） | v137（1920×1080） |
|---|---|---|
| 码流 | 内置 H.264 I_PCM IDR（手工构造，`codec/H264/Iris2SelfTest.cpp`） | 真实压缩 H.264 Constrained Baseline **Level 4.0**，`7,070 B`，SMPTE bars（`codec/H264/Iris2SelfTest1080p.h`） |
| 缓冲 | 连续 IOVA | **`kIOMemoryPageable` 散页 + `Iris2Smmu::MapScatter`**（1 GiB L3、批量 cache clean、IOVA 复用） |
| 结果 | `SELFTEST PASS` | `SELFTEST PASS`，`reason="ok (bit-exact)"` |
| Y CRC | `y_crc=0x8793c1c7` | `y_crc=0xe2eeaa67`（`2,073,600/2,073,600`） |
| UV CRC | `uv_crc=0x68a14dc6` | `uv_crc=0xb0d6c6a4`（`1,036,800/1,036,800`） |
| 耗时 | `252 ms` | `520 ms` |
| 故障 | `0` fault / `0` timeout | `last_err=0x0`、`irq 20/20`、`Stop -> ReleaseResources -> CloseSession` |

两条 CRC 均与宿主 `ffmpeg` 的解码结果逐字节一致 ⇒ **bit-exact**；1080p 的 SPS 裁剪
（`frame_crop_bottom_offset=4`，显示 `1920×1080` 而非 `1088` 行）被正确应用。
**128×128 与 1080p 背靠背连续跑零泄漏**（散页映射 / IOVA / 固件缓冲全部回收）。
M1.5 的 `MapScatter` 正是 M4 `IOSurface` 导入要复用的同一套散页通路。

### 2.3 M2 — HFI 层 / IOKit 服务 ⬜ ← **当前焦点**

> 21H461 静态规格已定稿，无黑盒：[`_work/modules/video/m2-apple-d5500-spec.md`](../../../_work/modules/video/m2-apple-d5500-spec.md)
> —— 8 selector 字节布局 / 状态机 `0→1→2→3`（`sel7` 必须先于 `sel0`）/ **无 `IOConnectMapMemory64`**（全走 `IOSurfaceID`）/
> ring 与 `0x410*(n&0xF)` 完成记录同块 surface / `com.apple.videotoolbox.hardwarevideodecoder` entitlement。

1. `hfi/` 队列环：3 条队列（CMDQ 0 / MSGQ 1 / DBGQ 2）、单包 ≤ 1024 B、每队列 50 槽 — 代码已在（`Iris2HfiQueue/Packet`）；
2. `HFI_CMD_SYS_INIT` → `SYS_INIT_DONE` — 真机已通；
3. **版本协商**：发 `HFI_PROPERTY_SYS_IMAGE_VERSION`，**取回字符串**才算通（IRIS2 没有固定协议号，见架构 §2.4）；
4. caps 读取：至少拿到 H.264/HEVC 支持、最大分辨率、DPB 需求（v130 V6 的 `dec_codecs`/`enc_codecs` 是其最低形态）；
5. 若是/否支持 **`HFI_PROP_DECODE_ORDER_OUTPUT`（`0x0300015b`）** 记录成一条 fact
   ——**先读 caps 再决定发不发，不能盲发**；
6. `services/` 起点：`AppleD5500` IOKit 服务挂入（要点见架构 §1.2 与 [`services/README.md`](services/README.md)）。

**通过判据**：

```
venus hfi: version="…" sys_init=0 caps=0x… max=…
venus q: cmd=… msg=… dbg=… drops=0
```

### 2.4 M3 — 解码会话 ⬜

1. `CreateDecodeDevice`(sel 0) → `sessionId`（出参 `+0x08`）；
2. `SET_PROPERTY` 一批：`HFI_PROPERTY_PARAM_FRAME_SIZE`（**INPUT**）/ `PROFILE` / `LEVEL` /
   `COLOR_FORMAT`（OUTPUT=`NV12_UBWC`、OUTPUT2=`NV12` 线性）/ `BUFFER_MODE` / `MULTI_STREAM`；
3. 内部缓冲：Host 侧算 `SCRATCH` / `SCRATCH_1` / `PERSIST_1` 并分配（**不发 `BUFFER_REQUIREMENTS`**）；
4. 输入：Annex-B 送 `EMPTY_INPUT_BUFFER`；输出：`FILL_OUTPUT_BUFFER` 完成事件；
5. SMMU stage-1：只用 **SID `0x2100`**（`venus_ns`），掩码 `0x400`，
   **绝不碰 `0x2104`/`0x2101`/`0x2103` 三个 secure SID**（架构 §2.6）；
6. H.264 首帧 → HEVC 首帧 → B 帧序列（验 DPB 行为）；
7. `SEQ_CHANGED` 重协商路径必须覆盖。

**通过判据**：

```
venus sess: id=1 codec=h264 w=1920 h=1080 dpb=<n> rc=0
venus dec: in=… out=… eos=0 err=0x0
venus irq: count=<n> ack=<n> wd=0 spur=0        ← count==ack，看门狗零
venus smmu: sid=0x2100 cb=<n> fault=0
```

### 2.5 M4 — 上屏 ⬜

> 21H461 静态规格已定稿：[`_work/modules/video/m4-iosurface-nv12-spec.md`](../../../_work/modules/video/m4-iosurface-nv12-spec.md)
> —— `kernel.macho` **零导出** `IOSurface` 符号（只能按 `__PLK_TEXT_EXEC` 地址绑定或走用户态）；对象/plane 偏移与
> `dc civac` + 逐行拷贝（IRIS2 stride 512 对齐 vs surface bpr < 512）；seed 闸门；`MAX_IN_FLIGHT_YCBCR=3`。

1. NV12 → `IOSurface`（`420v`/`420f`）：**写前 `IOSurfaceLock` 取 seed → 写 → `dc civac` →
   写后 seed 必须递增**（架构 §3.3 有 `OfflineMetalFrontend.mm:311` 的早退铁证）；
2. fence 化：`NativeMetalYCbCr` 并发上限 **3**（`NativeMetalYCbCr.rs:20`），第 4 帧必须排队而不是硬塞；
3. 交 surface 给显示侧，`dpu-scanout=2` 直扫。

**通过判据**：

```
venus out: seed=<n> civac=1 map=ok
venus disp: disp_dir=… disp_ret=… dpu_state=0x80000004
```

`disp_dir == disp_ret` 1:1 增长 = 真在屏画面由 DPU 直扫（不是残留帧）。

### 2.6 M4.5 — 10-bit HDR / UBWC / 长稳 ⬜（可选）

- P010 Linear（`x420`）10-bit HEVC Main10 解码；TP10 仅记录不实现；
- UBWC（`kona_ubwc_data`）评估：需 DPU 开 UBWC 解码路径 + `IOSurface` 认 tile 布局，收益是带宽；
- 长稳：多 session 并发、`SEQ_CHANGED` 抖动、看门狗恢复、Jetsam 下 surface 生命周期。

### 2.7 M5 — 硬件编码（`VtParavirt` 优先）⬜

- 首选 **`AppleVideoToolboxParavirtualizationDriver` / `...UserClient`**（`services/VtParavirt`）：
  21H461 的 `videocodecd` / `mediaplaybackd` 已带该 entitlement，5 selector，照 `QcomIris/kernel/VtParavirt.cpp` 模型；
- H.264 编码 ≤ 4K@60 / HEVC 编码 ≤ 4K@60（8-bit & 10-bit，HEIC grid 到 16384×16384）；
- 回退方案 `AppleAVE2Driver` **仅**在 paravirt 被 OS 版本门控挡死时启用（且需要额外 sandbox 授权）；
- 可选：VP9 解码（`vp9d`，8/10-bit，见 §2.8 能力表 P2）。

### 2.8 SM8250-AC IRIS2 全编码能力表 × iPadOS 21H461

| 能力 | IRIS2 硬件/固件规格 | 21H461 映射与优先级 |
|---|---|---|
| **H.264** | 解 8K@30 / 4K@120，编码最高 **4K@60** | 映射 `AppleD5500`（`H264H8.videodecoder`）— **P0** |
| **HEVC / HEIC** | 解 8/10-bit 8K@30 / 4K@120；编码 4K@60 + HEIC grid | 同 `AppleD5500`，`HEVCSupported=true` 门控 — **P0** |
| **VP9** | 解 8/10-bit（`vp9d`，见 `venus.b09` 串），**无编码** | 21H461 无原生 VP9 HW 插件；需自建 decoder 暴露给 VT — **P2 可选**（`codec/VP9/`） |
| **VP8** | 解+编（≤4K@120 / 编 ≤4K@60） | 无使用场景 — **P3 低优先** |
| **MPEG-2** | 解 1080p@30 | 不需要 — 不做 |
| **AV1** | **SM8250 无 AV1 硬件** | 21H461 走 `AV1SW.videodecoder` + Metal 软解 — 与我们无关 |
| **JPEG** | 不在 IRIS2 内；`cam_jpeg_enc@ac53000`（**仅编码**，`cam_smmu` SID `0x2040/0x2440`） | 属 camera 域；CPU `AppleJPEG` 已够快 — **低优先** |

吞吐上限：`8192×4320`（8K）、`7,833,600` MB/s、最大码率 220 Mbps 解 / 160 Mbps 编
（`venus.b09` 对单 session 编码明确报 `"exceeds the maximum encoding capability of 4K60"`）。

---

## §3 代码布局、构建与编码规范

### 3.1 统一媒体目录（`package/Media/`）

```
package/Media/
├── Audio/          DaguAudio 全栈（amp/board/dsp/hal/ipc/kernel/storage/usb/tests）
└── Video/          本包
    ├── core/       Iris2Power / Iris2Pas / Iris2Smmu / Iris2BufferCalc / Iris2Device / DaguVideoEntry
    ├── hfi/        Iris2HfiPacket / Iris2HfiQueue（纯逻辑，可 host 单测）
    ├── codec/      AnnexBConverter.*、H264/Iris2SelfTest.*、HEVC/、未来 codec/VP9/（可选）
    ├── services/   M2 `AppleD5500`、M5 `VtParavirt`（IOKit 层）
    ├── include/    跨层契约与常量（AppleD5500Abi.h / Iris2Regs.h / Iris2HfiTypes.h / Iris2FirmwareBlob.h）
    ├── firmware/   13 段 venus 固件（946,028 B，`.gitignore` 全忽略）
    └── tests/      host 单测 + run-host-tests.sh
```

`Camera/` **暂不创建**：camera 域（`cam_jpeg_enc` 等）当前无代码，等真正动工再开目录。

### 3.2 构建脚本（`scripts/dagu/`）

| 脚本 | 作用 |
|---|---|
| **`dagu-media-video.py`** | 视频包：汇编内核、生成 `DaguVideoFirmwareBlob.S`、产出 `libDaguVideo.a`（**由 `dagu-video.py` 更名而来**） |
| `dagu-media-audio.py` | 音频包主构建 |
| `dagu-media-audio-hal.py` / `build-dagu-media-audio-hal.py` | 音频 HAL 用户态组件 |

命名规则：媒体域脚本统一 `dagu-media-<domain>[-<component>].py`。旧名 `dagu-video.py` 已废弃。

### 3.3 编码规范

- **类型一律取 [`package/common/types.h`](../../common/types.h)**：`UINT8/UINT16/UINT32/UINT64`、`INT32`、`BOOL`、
  `VOID`、`CHAR8`、`ADDRESS`；例外只有 IOKit 虚函数覆盖与 `extern "C"` XNU 签名，且须就近注释（`AGENTS.md` §3.1）；
- **freestanding C++17**：零 STL、零异常、零 RTTI、**零静态构造器**（单测有静态断言把关）；
- 日志一律 `LOG_VERBOSE/DEBUG/INFO/WARN/ERROR/ALWAYS(TAG, SUB, …)` 且先在 `DebugTags.def` 注册，**禁止裸 `kprintf`**；
- `hfi/` 与 `codec/` 不 include 任何 IOKit 头（host 单测能跑的前提）；`core/` 不 include `services/`。

---

## §4 风险 / 缺陷表

| # | 风险 / 缺陷 | 影响 | 对策 | 状态 |
|---|---|---|---|---|
| R1 | ~~固件未提取~~ | ~~M1 完全阻塞~~ | 13 段已入库并 `.gitignore` 护栏 | 🟢 已消除（2026-12-13） |
| R2 | **`IOSurface` seed 不递增** ⇒ Metal 桥 `uploadSurface` 早退（`OfflineMetalFrontend.mm:311`） | 画面卡住但解码器"在跑"，最容易被误判成 SMMU/寄存器问题 | 写后显式递增 seed；判据行必打 `seed=`；host 测试覆盖"同 seed 必须跳过、递增必须上传" | 🟡 设计已定，未实现 |
| R3 | **GDSC 顺序搞反**（先 `mvs0` 后 `mvs0c`） | Venus 起不来，误报成 `invalid setting for UC_REGION` | 顺序写死在 `core/Iris2Power.cpp`，并回读两个 GDSC 再继续 | 🟢 真机验证顺序正确 |
| R4 | **secure SID 误用**（`0x2104`/`0x2101`/`0x2103`） | SMMU fault 且**无法恢复**（无 TZ 授权） | 只用 `0x2100` + 掩码 `0x400`；SID 在 `include/` 里是常量不是字面量 | 🟢 真机 CB=71 无 fault |
| R5 | **carveout 在未声明的 bank 0** | 有人误以为 `0x86e00000` 可被 `alloc` | 架构 §2.1 明确"记录不是分配器输入"；与 GPU `kZapPhys` 同构 | 🟢 已记录 |
| R6 | **GIC cell 数写错**（stock 3-cell vs 本树 4-cell） | 中断挂到错行 → 永远收不到 | dagu.dts 已写 4-cell `<0 0xae 4 0>` 且 `dtc` 通过 | 🟢 已消除（INTID 206 实收） |
| R7 | **HFI 版本写死常量** | 换固件立刻崩 | 版本从 `HFI_PROPERTY_SYS_IMAGE_VERSION` 问，不硬编码 | 🟢 已定（已取到真串） |
| R8 | 本板 `vsync=60` 策略 vs 面板原生 120 Hz | 24/30 fps 内容 3:2 抖动 | M4 后再定是否回 120 Hz / 做帧率匹配；**策略值不是硬件限制** | 🟡 待 M4 |
| R9 | `HFI_PROP_DECODE_ORDER_OUTPUT` 未必被本固件支持 | B 帧输出顺序需用户态重排 | M2 读 caps 后决定；不支持则 Host 侧承担重排 | 🟡 待 M2 |
| R10 | `dts/dagu.dts` 的定位规则是"只放内存节点"（`AGENTS.md` §3） | 视频 MMIO 节点与该规则有张力 | 四个节点**全 `disabled`**，行为零变化；M3 绑定前若需调整落点，先问用户 | 🟢 已记录（见 §6 D5） |
| R11 | **`GET_PROPERTY(BUFFER_REQUIREMENTS)` 打崩固件**（`SYS_ERROR 0xdeadbead`） | 触发后只能重启链路，误判成"固件挂死" | 内部缓冲改 Host 侧算（`core/Iris2BufferCalc.h`）；`SYS_ERROR` 必 dump SFR | 🟡 v130 修（V5/V7） |
| R12 | **split-mode DPB 假设错**：单 `OUTPUT` 只认 `NV12_UBWC` | 线性 NV12 直接被拒，`ConfigureDecode` 失败 | `OUTPUT`=`NV12_UBWC` + `OUTPUT2`=线性 `NV12` + `MULTI_STREAM`（V3） | 🟡 v130 修 |
| R13 | 最小分辨率 **96×96**（不是 64×64） | 小流触发 `0x1008`，被误读成属性错 | 自测流固定 128×128，闸门写死 96×96（V1） | 🟡 v130 修 |

---

## §5 设备树验证记录（M0）

命令（用现有 `board.toml` 的 `include_dirs = ["soc:dts"]` 解析出的实际路径）：

```sh
dtc -I dts -O dts \
    -i out/feeds/UniXNU-sm8250-common-a7c5a8ff/dts \
    -o /tmp/dagu-new.dts dts/dagu.dts
```

结果：

- **EXIT=0，零告警**（改前基线同样零告警，故无"新增噪声"）。
- 产物 diff 与基线比对：**纯新增 135 行，0 处删改**（`git diff -U0` 无 `-` 行）。
- 重定义冲突排查：`sm8250.dtsi`（110 行）里 grep `vidc|venus|videocc|pil_video|apps_smmu`
  **零命中** ⇒ 无同名节点可冲突。
- `sm8250.dtsi` 没有 `soc:` 标签，故用 dtc node-path 形式 `&{/soc}`（dtc 1.8.1 支持，已实测）。
- 中断 4-cell 已验证：编译产物里是 `<0x00 0xae 0x04 0x00>`（SPI 174 / level-high / 4-cell）。

**未做**（诚实记录）：

- 未跑完整 `unixnu` 构建。四个节点 `status="disabled"` ⇒ `scripts/unixnu/devicetree.py`
  的 `hardware = [e for e in entries if 'unixnu,adt-name' in e.properties and e.enabled()]`
  不会收集它们，ADT/arm-io 结构不变；这是**推导**，不是实测。
- 若 M3 要把 `vidc` 打开成 arm-io 节点（`status="okay"` + `unixnu,adt-name`），
  必须重跑 `unixnu` 全量构建并按 `AGENTS.md` §5 验证最小集核对。

### 有意省略的属性（及原因）

| 省略 | 原因 |
|---|---|
| `clocks` / `resets` phandle | 指向 gcc(`0x16`) / videocc(`0x6a`)，本 stub 树没有这些节点；写悬空 phandle 直接 `dtc` 失败。号数已记在 `clock-names` + 注释里（gcc `0xce`/`0x2b`，videocc `0x05`/`0x02`/`0x02`） |
| `vidc` 的 `iommus` | `apps_smmu` 不在 stub 里；venus_ns stage-1 是 M3 的事。以注释形式留 `iommus = <&apps_smmu 0x2100 0x400>` |
| GDSC 独立节点 | 两个 GDSC 是 videocc 的子域（`0xabf0bf8` / `0xabf0d18`），驱动直接通过 videocc 窗口操作，与 `package/Power` 对 PMIC 的做法一致 |

---

## §6 偏离与决策记录

| # | 决策 | 理由 |
|---|---|---|
| D1 | **stateful 解码**（DPB 交固件） | stateless 要把 SPS/PPS/参考帧列表/POC/DPB 全搬到 Host，工作量差一个量级且每个 profile 重写 |
| D2 | **同名 IOService 接管 `AppleD5500`**，不做 paravirt | 21H461 上**没有** `ParavirtDriver`/`AppleAVD`，sheng 的 paravirt 路线在此不可用（**解码**；**编码** M5 反而要用 paravirt，因其 entitlement 已在） |
| D3 | **DT 绝不写苹果式 compatible**（如 `vxd,s5l8920x`） | 会激活原生 `AppleD5500` kext 按苹果寄存器图访问我们的 MMIO ⇒ 立即硬故障 |
| D4 | **NV12 Linear**，不用 UBWC | DPU 直扫 + `IOSurface` `420v/420f` 描述天然匹配；UBWC 留 M4.5 后评估。**注**：DPB 侧 `HFI_BUFFER_OUTPUT` 只接受 `NV12_UBWC`（V3），故实际是 split-mode：DPB 参考帧 UBWC、显示输出 OUTPUT2 线性 |
| D5 | 视频节点**入 `dts/dagu.dts`** 而非 `sm8250.dtsi` | `sm8250.dtsi` 在 `out/feeds/`（生成物，不可改）；且 `AGENTS.md` 规定设备树改动只进板级 DTS。**注**：`AGENTS.md` §3 把 `dts/dagu.dts` 描述为"只放内存节点"，本包新增了 3 个 MMIO 节点——因全 `disabled`、行为零变化、且是 M3 绑定的必要前提，M0 按任务书执行；若需重新落点，M3 前请示用户 |
| D6 | `AppleD5500Abi.h` 里未证明语义的字段一律 `field_XXX`/`reserved_XXX` | 宁可头文件看着"半成品"，也不把错误语义固化进 ABI |
| D7 | 统一媒体目录 `package/Media/{Audio,Video}/`，**不建 `Camera/`** | 音频与视频同属 media 域，统一命名便于脚本/构建对齐；camera 无代码，空目录只会误导 |
| D8 | 内部缓冲 `SCRATCH`/`SCRATCH_1`/`PERSIST_1` **Host 侧计算** | 固件以 `SYS_ERROR 0xdeadbead` 拒绝 `BUFFER_REQUIREMENTS`；Host 算反而更可控、可单测 |
| D9 | HFI 队列内存用 **`Device-nGnRnE` 非缓存** | 固件按物理地址直写队列；缓存一致性交给映射属性而不是手动 `dc` |

---

## §7 与其它包的交界（只列接口，不重复架构文档）

| 对方 | 我们要给的 | 我们要拿的 |
|---|---|---|
| `package/Media/Audio` | 无（不共享代码），共享 `scripts/dagu/dagu-media-*.py` 命名与构建约定 | 真机 bringup 调试手法（USB CDC 命令、host 单测骨架） |
| `package/Adreno650` | 无（不共享代码） | PAS/SCM 调用样板、`.incbin` 嵌入法、ISR "不打日志"教训 |
| 显示（`dpu-scanout=2`） | NV12 `IOSurface` + fence | 直扫 + `disp_dir == disp_ret` 判据 |
| Metal 桥（只读） | 递增 seed、`dc civac`、按 fence 排队 | `NativeMetalYCbCr` 做 YCbCr→RGB（并发 3） |
| `NativeUfs` SMMU | 只用 SID `0x2100` | 复用现有 stage-1 抽象，**不另建第二套 SMMU** |

---

## §8 下一步（按序）

1. ~~**v130 收口 M1**~~ ✅（128×128 PASS，v136）；~~**v137 收口 M1.5 1080p**~~ ✅（bit-exact，见 §2.2）；
2. **M2（当前焦点）**：`hfi/` 能力自证（`dec_codecs`/`enc_codecs` + `DECODE_ORDER_OUTPUT` caps）→
   `services/AppleD5500` 按 [`m2-apple-d5500-spec.md`](../../../_work/modules/video/m2-apple-d5500-spec.md) 挂入；
3. **M3**：会话与首帧（H.264 → HEVC），同时把 SID `0x2100` stage-1 + `IOSurface` 页映射打通；
4. **M4**：按 [`m4-iosurface-nv12-spec.md`](../../../_work/modules/video/m4-iosurface-nv12-spec.md) 做 `IOSurface` seed/fence 通路，
   先 host 单测钉死"同 seed 必跳过、递增必上传"；
5. **M4.5**：P010 10-bit / 长稳；**M5**：`VtParavirt` 编码 spike（1 天可行性验证优先于完整实现）。

---

## §9 变更记录

| 日期 | 变更 |
|---|---|
| 2026-12-13 | **M0 建档收口**。① `ARCHITECTURE.md` 新建（链路 / 8-selector 契约 / IRIS2 硬件 / 数据通路 / 判据 / 目录分层；v130 起目录改为 §3 统一媒体布局）；② 本文件新建（§0 现状 / §1 固件阻塞 / §2 五个里程碑与判据 / §3 十条风险 / §4 DT 验证记录 / §5 六条决策 / §7 下一步）；③ `firmware/.gitignore`（`*.mdt` `*.b*` `*.mbn` `*.elf` `*.bin` + 全忽略 + 白名单）与 `firmware/README.md`，`git check-ignore` 逐文件实测；④ `dts/dagu.dts` 纯新增 135 行：`pil_video_region@86e00000`（5 MiB no-map）+ `videocc@abf0000` / `vidc@aa00000`（`interrupts = <0 0xae 4 0>`）/ `qcom,venus@aab0000`（PAS 9），全部 `disabled`，`dtc` 1.8.1 零告警；⑤ `_work/modules/media/` 设计文档与 `_work/index.md` 登记。 |
| 2026-12-13 | **M1 内核骨架 + XNU 编译链接通过**。① `core/Iris2Power.{h,cpp}`（`mvs0c→mvs0` GDSC、GCC/VideoCC 复位时钟、HPG 6.1.2 下电）、`core/Iris2Pas.{h,cpp}`（PAS 9 `0x86e00000` 5 MiB，支持 split `.mdt+.bXX` 与单文件 `.mbn`）、`core/Iris2Smmu.{h,cpp}`（`apps_smmu@15000000` SID `0x2100` 私有 translating CB + 32-bit IOVA 窗口避开 >4 GiB 截断）；② `core/Iris2Device.{h,cpp}`（Boot/`CTRL_STATUS`/SFR/INTID 206+轮询/HFI 会话状态机/`SEQ_CHANGED` 重算）、`codec/H264/Iris2SelfTest.{h,cpp}`（内置 H.264 I_PCM IDR 自测流）、`core/DaguVideoEntry.{h,cpp}`（`dagu_video_late_start` + `dagu_video_handle_command` `video.*`）；③ `hfi/Iris2HfiPacket.*` + `hfi/Iris2HfiQueue.*`、`include/Iris2FirmwareBlob.h`、`board.toml` `[kernel].archives`、`configs/dagu_defconfig` `force_load`、`DaguDisplayGlue.cpp` & `DaguUsbCdc.cpp` 弱符号接入；④ 宿主机 4 套件 **1,667/1,667 checks PASS**（ASan+UBSan 全绿，0 静态构造器），真实 XNU SDK `build-all.sh kernel` **exit 0 / 0 warning**，`libDaguVideo.a`（784,880 B，10 成员）强定义链接入 `kernel.macho`（`fdb0ed1d…`，+104 KiB）。 |
| 2026-12-13 | **v129 真机 bringup 全通**。① 固件 13 段（`venus.mdt` + `b00..b10` + `b19`，**946,028 B**）入库并 `.gitignore` 实测 IGNORED；② `video.bringup` 323 ms 打通：GDSC `mvs0c→mvs0` → `apps_smmu` **CB=71**（SID `0x2100`）→ PAS 9 → `Device-nGnRnE` 队列 → GIC **INTID 206** → `SYS_INIT_DONE` **2 ms**（`err=0, props=77`）→ 固件版本 `"…VIDEO.VPU.1.0-00113-PROD-1…:CRM"` → `SESSION_INIT_DONE sid=1 err=0`；③ `video.selftest` 于 `ConfigureDecode()` 定位 5 处协议差异（最小分辨率 96×96、`FRAME_SIZE` 属 INPUT、`OUTPUT` 仅 `NV12_UBWC` 需 split-mode DPB、解码器不发 `FRAME_RATE`、`BUFFER_REQUIREMENTS` 触发 `SYS_ERROR 0xdeadbead`）。 |
| 2026-12-13 | **v130 文档同步（M1 closure 计划）**。① 全量路径迁移 `package/Video/` → **`package/Media/Video/`**，`kernel/` → **`core/`**，`dagu-video.py` → **`dagu-media-video.py`**；② 新增 §3「代码布局、构建与编码规范」（统一 `package/Media/{Audio,Video}`、`scripts/dagu/dagu-media-*` 命名、`package/common/types.h` + freestanding C++17 + 零 STL/零静态构造器）；③ §1 固件由"阻塞"改为"已解决"并记录 13 段/946,028 B；④ §2.2 增补 **v130 V1–V8 待办清单**（128×128 自测、`FRAME_SIZE`、split-mode DPB、丢 `CONFIG_FRAME_RATE`、Host 侧 `SCRATCH/SCRATCH_1/PERSIST_1`、`dec_codecs`/`enc_codecs`、`SYS_ERROR` dump SFR）；⑤ 新增 §2.8 **IRIS2 全编码能力表 × 21H461**（H.264/HEVC P0、VP9 P2、VP8 P3、MPEG-2 不做、AV1 无硬件、JPEG 属 camera 域）；⑥ 里程碑表扩为 M0–M5（含 M4.5 10-bit/UBWC/长稳）；⑦ 风险表 R11–R13 新增（`0xdeadbead`、split-mode DPB、96×96 下限），R1/R3/R4/R6 关闭；⑧ 决策 D7–D9 新增（统一媒体目录、Host 侧缓冲计算、`Device-nGnRnE` 队列）。 |
| 2026-12-13 | **M1 + M1.5 收官（真机实证）**。① **v136**：128×128 H.264 I_PCM 自测 `SELFTEST PASS`，`y_crc=0x8793c1c7` / `uv_crc=0x68a14dc6`（与 `ffmpeg` bit-exact）、`252 ms`、0 fault/0 timeout；② **v137**：1920×1080 真实压缩 H.264 Constrained Baseline Level 4.0（`7,070 B` SMPTE bars）经 `kIOMemoryPageable` + `Iris2Smmu::MapScatter`（1 GiB L3 / 批量 cache clean / IOVA 复用）`SELFTEST PASS`，`y_crc=0xe2eeaa67`（2,073,600/2,073,600）、`uv_crc=0xb0d6c6a4`（1,036,800/1,036,800）、`reason="ok (bit-exact)"`、`520 ms`、`last_err=0x0`、`irq 20/20`、`Stop -> ReleaseResources -> CloseSession` 干净收尾，128×128+1080p 背靠背零泄漏；③ 里程碑表 M1 转 ✅ 并新增 **M1.5** ✅；④ M2/M4 21H461 静态规格定稿（`_work/modules/video/m2-apple-d5500-spec.md`、`m4-iosurface-nv12-spec.md`），**下一焦点 M2（`AppleD5500`）**。 |

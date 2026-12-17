# package/drivers/Video — 视频硬件编解码计划与进度（Living）

> 这是**计划与进度**的唯一权威文档；架构、契约、寄存器、判据见 [`ARCHITECTURE.md`](ARCHITECTURE.md)。
> 规则：每次推进**就地修订**对应小节，并在 §9 变更记录留一行；**不要只在文末追加**。
> 时间基准：北京时间。最近更新：**2026-12-16（`72b02b3` / `boot-mk-build-20261216-1721.img`）**（**M0–M4.5 解码 + M5.0/M5.1 编码全线真机验收通过**，并已随整仓重构统一迁回顶层 **`package/drivers/Video/`** + GNU Make `build.mk` 单归档 `libDaguVideo.a` 真机回归通过）。
>
> 目录归属：本包 2026-12-16 按「1 个一级目录 = 1 个 `.a`」规范迁回顶层单包目录；2026-12-17 整仓重整后现位于
> **`package/drivers/Video/`**（同层 `package/drivers/Audio/`，暂无 `Camera/`）。迁移沿革见 §9。

---

## §0 一句话现状

**M0–M4.5 解码 + M5.0/M5.1 编码全线真机验收通过（v136 → v159）：**M0（协议/ABI/DT/文档）、M1（128×128 I_PCM）、M1.5（1080p 真实码流 + scatter-gather SMMU）、**M2（`AppleD5500`/`AppleD5500UserClient` 双归档、`dagu-video=1` 开机自动发布、`IOSurface` 13 符号绑定）、M3（真实 SPS 准入 + 共享 `DaguRpmh` + IRIS2 四档 OPP + 63 槽记录环，720p60/1080p60/4K30/4K60 全通）、M4（`COLOR_FMT_NV12_128` + SMMU Dummy-Page 零拷贝直出 `IOSurface`）、M4.5（IRIS2 多会话并发 + fail-closed `dc civac` 门禁 + `OpenSession` 两阶段拆锁）、M5.0（IRIS2 `venc` 编码引擎 + `video.enctest`）、M5.1（路线 A `AppleVideoToolboxParavirtualizationDriver` `,ver=3`：`VtParavirt` 服务 + 协议状态机 + 硬件编码桥，WebCodecs H.264/HEVC 全绿）。**
**下一焦点 = M5 之后的顺延项**（`realtime`/`ftvc` 路由、长稳与 Jetsam 观察、UBWC、10-bit/P010、VP9 解码 P2，见 §8）。

1. **宿主机门禁全绿**：Video **12 套 / 11,049 checks**（11 TU 门禁、0 静态构造器、0 告警）：`test_apple_d5500` 1,297 / `test_d5500_annexb` 1,357 / `test_iris2_buffer_calc` 1,899 / `test_iris2_hfi` 1,563 / `test_iris2_hw_bringup` 1,415 / `test_iris2_session` 1,004 / `test_iris2_session_runner` 418 / `test_selftest_1080p` 72 / `test_sps_caps` 441 / `test_video_surface` 510 / **`test_vtparavirt_core` 361** / **`test_vtparavirt_wire` 712**；共享 `package/soc/Qcom/{spmi,rpmh}/tests` **2 套全绿（329 spmi + 314 rpmh）**；
2. **统一单归档（2026-12-16 `72b02b3` 合并）**：`package/drivers/Video/build.mk` → `scripts/dagu/dagu-media-video.py` 产出唯一归档 **`libDaguVideo.a`**（硬件层全 TU 保持 **0 静态构造器**，服务层 `AppleD5500.o` + `VtParavirtService.o` 合计 **2 条** `__GLOBAL__sub_I_*.cpp` 由 `scripts/dagu/macho_gate.py` 逐 TU 断言；原 `dagu-media-video-service.py` / `libDaguVideoService.a` 已合并移除）。`dagu-video=1`（`board.toml` 现行默认）⇒ 开机自动 bring-up 并发布 `AppleD5500` 与 `AppleVideoToolboxParavirtualizationDriver`，**早于 `mediaplaybackd`/`videocodecd`**；USB CDC `video.*` 命令就位（`video.status/bringup/selftest/enctest/perf/opp/publish/encpublish`）；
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

**M2–M4.5 收口数据（真机实证，逐条判据见 §2.3–§2.6）**：

- **M2（v138–v145）**：`AppleD5500` / `AppleD5500UserClient` 双归档发布（`libDaguVideo.a` 0 静态构造器 + `libDaguVideoService.a` 1 条 `__GLOBAL__sub_I_AppleD5500.cpp`）；`dagu-video=1` 开机自动发布，早于 `mediaplaybackd`；`DaguVideoSurface` 13 条 `IOSurface` 符号 8 B 序言校验绑定；`sel7` `setAsyncReference64` + 6 参数 `sendAsyncResult64`（`args[2]=rec_slot`）；`dagu_video_module_init()` 解耦 Display 独立启动。
- **M3（v146–v151）**：`SpsParser` + `VideoCodecCaps` 真实 SPS 准入（H.264/HEVC 8-bit 4:2:0 至 4K@60，10-bit/8K 精准拒回软解）；修复 260–515 B AVCC 帧起始码碰撞（v147）；共享 `package/soc/Qcom/rpmh/DaguRpmh`（双 Active TCS 0/1 仲裁，Audio/USB/Video 共用）+ SM8250 IRIS2 **4 档双轨 OPP**（`240/338/366/444 MHz`，`mmcx+mx`）+ `kona` `msm_vidc_calc_freq_iris2` 自动升降频与 `video.opp`（v150–v151）；`kRingRecordCount` 扩至 **63 槽**（`% 63`）、`video.perf` 逐阶段微秒打点；**720p60 / 1080p60（含真 B 帧）/ 4K30 / 4K60 全通**。
- **M4（v152）**：IRIS2 线性 OPB 切换为高通官方 `COLOR_FMT_NV12_128`（128×32/16）；SMMU Dummy-Page 零拷贝直出 `IOSurface`（6 规则 `PlanZeroCopyNv12_128` + 1 页常驻 4 KB `DummyPagePa`，`dagu-video-zc=<1|0>` 默认 1）+ `Iris2Smmu::Unmap` 空 L3 页表回收 + sel0 传递 coded 尺寸（消除首帧 570 ms 重建）；真机 Safari 4 路（含 90 Mbps 4K30、4K60）**1,798 帧 `zc hits=1798/1798 (100%)`、`copy=0/0us`、`err=0`**。
- **M4.5（v153/v154）**：多会话并发（`Iris2Session sessions[6]`）+ fail-closed `dc civac` 门禁 + `OpenSession` 两阶段拆锁；v154 **`1903/1903` 帧 100% 零拷贝**、`err=0`、`stray=0`、`mapped=0`，`map` 均值 **66.0 → 11.0 ms（-83.3%）**、峰值 **1038.6 → 184.4 ms（-82.2%）**、`tot` 峰值 **1068.7 → 243.2 ms（-77.2%）**。
- **M5.0（编码引擎）**：IRIS2 `venc` 会话（`HFI_BUFFER_INPUT` + `OUTPUT` 码流 + 码控属性，与解码共用 `HFI_PACKETIZATION_4XX` 单表）+ `Iris2EncSelfTest` + `video.enctest[ hevc|1080p|128s|noloop]`；**脱离苹果栈证明硬件出码流**。
- **M5.1（v155–v159，`VtParavirt` `,ver=3`）**：`AppleVideoToolboxParavirtualizationDriver` / `...UserClient` + 纯 C++ 协议状态机（`VtParavirtCore`，host 可单测）+ `VtParavirtWire`（`vtpv` 头 / para / bplist / AVCC / `Eemt` 分片）；`esup` 10 键、`Epba` 两像素格式、`eset ProfileLevel` 透传 HFI profile；v157 参数集 4 槽淘汰、v158 `guest-reply`/`efrm` 采样诊断、**v159 补齐 `epfr`**（H.264 首帧丢帧的唯一根因）。
- **10-bit HEVC 调研定论**：21H461 `H264H8.videodecoder` 的 10-bit 枚举字段**仅清零、从未赋值**，`SetProperty` 写死 `'420v'` ⇒ `AppleD5500` 路径**不可达**（10-bit 暂缓；若需则随 M5 `VtParavirt`）。

**M5.1 真机验收矩阵（`v159`，`boot-v159-vtpv-epfr-20261215-0756.img`，SHA-256 `37fe42d1…4b4998c3`）**：WebCodecs H.264 & HEVC `quality` 7/7 用例**全 10/10、`ts=0` 零丢帧**；长序列 1080p 各 **90/90**（H.264 ~13.8 fps / HEVC ~13.6 fps）；`VideoDecoder` 硬解闭环 **90/90**；MediaRecorder 720p/1080p H.264 全通；内核 **`VtParavirt frames=504 err=0`**、`AppleD5500 frames=2136 err=0`（编解并存）、`HFI timeouts=0`。

**下一焦点 = M5 之后的顺延项**（`latencyMode:'realtime'` 的 `ftvc` 路由、长时循环 Jetsam、UBWC、10-bit/P010、VP9 P2），清单见 §8。M2/M4 的 21H461 静态规格仍可查：[`m2-apple-d5500-spec.md`](../../../_work/modules/video/m2-apple-d5500-spec.md)、[`m4-iosurface-nv12-spec.md`](../../../_work/modules/video/m4-iosurface-nv12-spec.md)、[`m2-iosurface-bind-table.md`](../../../_work/modules/video/m2-iosurface-bind-table.md)。

| 里程碑 | 内容 | 状态 |
|---|---|---|
| **M0** | 架构文档 + 设备树骨架 + 固件入库护栏 + host 契约 | ✅ **2026-12-13 完成** |
| **M1** | 电源/GDSC + PAS 9 + `apps_smmu` SID `0x2100` + IRIS2 `SYS_INIT` + 128×128 H.264 I_PCM 自测 + XNU 集成 | ✅ **完成（真机实证，v136 bit-exact）** |
| **M1.5** | 1920×1080 真实码流 + `kIOMemoryPageable` 散页 + `Iris2Smmu::MapScatter`（1 GiB L3 / 批量 clean / IOVA 复用） | ✅ **完成（真机实证，v137 bit-exact）** |
| **M2** | `AppleD5500` / `AppleD5500UserClient` 双归档 + `HEVCSupported` + `IOSurface` 绑定（13 符号 8 B 序言）+ `dagu-video=1` 开机自动发布（早于 `mediaplaybackd`） | ✅ **完成（v138–v145 真机）** |
| **M3** | 真实 SPS 准入（H.264/HEVC 8-bit 4:2:0 至 4K@60）+ 共享 `DaguRpmh` + IRIS2 四档 OPP + 63 槽记录环；720p60/1080p60/4K30/4K60 | ✅ **完成（v146–v151 真机）** |
| **M4** | `COLOR_FMT_NV12_128` + SMMU Dummy-Page 零拷贝直出 `IOSurface`（seed 递增）→ `dpu-scanout=2` 上屏 | ✅ **完成（v152 真机，1,798/1,798 帧零拷贝）** |
| **M4.5** | IRIS2 多会话并发 + fail-closed `dc civac` 门禁 + `OpenSession` 两阶段拆锁；10-bit 调研定论 | ✅ **完成（v153/v154 真机，1,903/1,903 帧零拷贝）** |
| **M5.0** | IRIS2 编码引擎（`venc` 会话 / 码控属性）+ `Iris2EncSelfTest` + `video.enctest` | ✅ **完成（真机出码流）** |
| **M5.1** | 路线 A `AppleVideoToolboxParavirtualizationDriver`（`VtParavirt`，`,ver=3`）：5 selector + 协议状态机 + 硬件编码桥 | ✅ **完成（v155–v159 真机，WebCodecs 10/10 零丢帧）** |

---

## §1 固件（已解决 ✅）

| 项 | 值 |
|---|---|
| 落点 | `package/drivers/Video/firmware/` |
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
git -C <repo> status --short package/drivers/Video/firmware      # 必须为空
git -C <repo> check-ignore -v package/drivers/Video/firmware/venus.mdt   # 必须命中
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

### 2.3 M2 — `AppleD5500` IOKit 服务 ✅（v138–v145，2026-12-13）

> 规格与实现对照：8 selector 字节布局 / 状态机 `0→1→2→3`（`sel7` 必须先于 `sel0`）/ **无 `IOConnectMapMemory64`**（全走 `IOSurfaceID`）/ ring 与 `0x410*(n&0xF)` 完成记录同块 surface / `com.apple.videotoolbox.hardwarevideodecoder` entitlement —— 见 [`m2-apple-d5500-spec.md`](../../../_work/modules/video/m2-apple-d5500-spec.md)、[`m2-iosurface-bind-table.md`](../../../_work/modules/video/m2-iosurface-bind-table.md)。

**已交付（v145 真机全绿）**：

1. **双归档分工**：`libDaguVideo.a`（硬件/协议层，**0 静态构造器**）+ `libDaguVideoService.a`（`AppleD5500.o` 单成员，**唯一** `__GLOBAL__sub_I_AppleD5500.cpp`——IOKit 服务需要 C++ 静态初始化，与硬件层「零静态构造器」门禁分别管，互不污染）；
2. **发布时序**：`dagu-video=1` 时 `dagu_video_module_init()` 由 `DaguBoardInit` 的 `L3_EARLY_SERVICES`（prio 20 `video`，`patches/xnu/dagu-board-bsd-init.patch` → `dagu_board_init_run_bsd()`）在 `bsd_init` 早期 bring-up 后调用 `dagu_video_service_publish()`（弱符号，由服务归档强定义覆盖）⇒ `AppleD5500` 在 IORegistry 里**早于 `mediaplaybackd`** 出现（晚一步就是一个「找不到硬件」的静默回软解）；
3. **与 Display 解耦**：`dagu_video_module_init()` 不再依赖 Display 初始化顺序，Display 缺席也能独立启动；
4. **`IOSurface` 绑定**：`DaguVideoSurface` 解析 `IOSurfaceRoot`，逐条绑定 **13 条 `IOSurface` 符号**并做 **8 字节序言校验**（`kSurfacePrologueBytes`）——`kernel.macho` 对这些符号**零导出**，只能按地址绑定+验身；
5. **异步回调**：`sel7` 走 `IOUserClient::setAsyncReference64()`（不调则客户端 `CFMachPort` 跳 `0x0`）；完成通知按 kext 语义 6 参数 `sendAsyncResult64(ref, status, {frame, status, rec_slot, 0, 0, 0}, 6)`，**`args[2]` = `0x410` 记录槽号**（kext `0x20187fc48` 对它**无掩码**，客户端按它现读记录）；
6. **记录环 63 槽**：`kRingRecordCount = 63`（**不是 2 的幂**，`n = frameIndex % kRingRecordCount`，绝不能用 `& (count-1)`）；ring 记录区容量 `(ring_surface.size - ring_size) / 0x410` 动态取、上限 63；
7. **seed 递增**：零拷贝与回拷两条路径都在交付前 `MarkDirty()`（`device_lock` + `device_unlock` 一对）⇒ `IOSurface::seed` 前进，`OfflineMetalFrontend.mm:311` 的早退闸门放行（架构 §3.4）。

**通过判据（真机已达成）**：

```
venus publish: service=AppleD5500 userclient=1 order=pre-mediaplaybackd
venus surface: iosurface=13/13 prologue=ok
venus sel7: async_ref=1 out4=ok
venus ring: records=63 stride=0x410 mod=ok
```

### 2.4 M3 — 解码会话与真实码流准入 ✅（v146–v151，2026-12-13/14）

1. **真实 SPS 准入**：`codec/SpsParser`（H.264/HEVC 双解析）+ `codec/VideoCodecCaps.h` 从码流读 profile/level/位深/chroma/分辨率并逐项过门禁——**H.264/HEVC 8-bit 4:2:0 至 4K@60 放行，10-bit / 8K 精准拒回软解**（不再把不支持的流送进固件等 `SYS_ERROR`）；
2. **v147 起始码碰撞修复**：260–515 B 的 AVCC 帧，其 NAL 长度前缀里可能现出 `00 00 01`，扫描式转换会把它当起始码⇒ `AnnexBConverter` 改**按 NAL 长度切片**输出，不做扫描替换；
3. **共享 RPMh**：`package/soc/Qcom/rpmh/DaguRpmh`（**双 Active TCS 0/1 仲裁**，Audio/USB/Video 共用一套）；两个 Active TCS 都忙时 `SendActive()` **什么都不写**并返回 `-EBUSY`（绝不抢槽），200×10 µs 后才放弃；
4. **IRIS2 四档双轨 OPP**：`240 / 338 / 366 / 444 MHz`（`mmcx` + `mx` 双轨 ARC 电平）；升频按 `kona` 的 `msm_vidc_calc_freq_iris2`（`max(VPP, VSP, FW)` 周期 → 向上取档）自动决策，`video.opp` 支持只读快照与手动切换；
5. **吞吐实测全通**：**720p60 / 1080p60（含真 B 帧）/ 4K30 / 4K60** 全部解码成功，`err=0`、无 SMMU fault、无看门狗；
6. **观测**：`kRingRecordCount` 扩到 **63 槽**支撑高帧率不覆盖未读记录；`video.perf` 逐阶段微秒打点（转换 / 入队 / 解码 / 交付）。

**通过判据（形态）**：

```
venus caps: h264=8bit420:4k60 hevc=8bit420:4k60 depths=8
venus opp: cur=444MHz mmcx=<lvl> mx=<lvl> auto=1 src=kona
venus dec: 1080p60 bframes=1 err=0 wd=0
```

### 2.5 M4 — `NV12_128` + Dummy-Page 零拷贝直出 `IOSurface` ✅（v152，2026-12-14）

> 21H461 静态规格：[`m4-iosurface-nv12-spec.md`](../../../_work/modules/video/m4-iosurface-nv12-spec.md)。

1. **线性 OPB 换几何**：IRIS2 线性输出改为高通官方 `COLOR_FMT_NV12_128` —— `Y_STRIDE = ALIGN(w,128)`、`Y_SCANLINES = ALIGN(h,32)`、`UV_SCANLINES = ALIGN((h+1)/2,16)` （`msm_media_info.h:835/927/973/1255`，`venus.b09` 要求 FTB `alloc_len >= VENUS_BUFFER_SIZE(NV12_128)`）⇒ 与之前手写的线性布局**不兼容**，换格式必须整条链路一起换；
2. **SMMU Dummy-Page 零拷贝**：`PlanZeroCopyNv12_128` **6 条安全规则**（两 plane 且格式为 2-plane 8-bit NV12 `420v/420f`、coded ≥ 96、两个 plane 的 `bytes_per_row` **精确等于** stride、plane offset 4 KB 对齐且 `p1 > p0`、Y/UV 段装得下可见行、页号+页数不越界）；**任一不满足 ⇒ 整帧回退 memcpy**（不猜、不部分映射）。IRIS2 侧比 surface 多出来的尾部页由 **1 页常驻 4 KB `DummyPagePa`** 填黑洞；`dagu-video-zc=<1|0>`（**默认 1**，`=0` 一行回退到 v151 的「内部 OPB + 回拷」）；
3. **`Iris2Smmu::Unmap` 回收空 L3**：`kMaxL3` 从「寿命上界」改成「并世上界」（`kMaxL3=1024`、`kMaxMappings=512`、`kMaxDmaSlots=256`），否则第 4 路 4K 会话必然 `kErrTableFull`；
4. **sel0 传递 coded 尺寸**：消除首帧 570 ms 的重建（旧路径按显示尺寸建 OPB，遇到 1088 行裁剪流只能重来）；
5. **真机实测（Safari 4 路并发，含 90 Mbps 4K30 / 4K60）**：**`zc hits=1798/1798 (100%)`、`copy=0/0us`、`err=0`**。

**通过判据（真机已达成）**：

```
venus zc: hits=1798/1798 (100%) copy=0/0us err=0
venus out: seed=<n> disp_dir=<n> disp_ret=<n>
```

### 2.6 M4.5 — 多会话并发 / 缓存门禁 / 拆锁 ✅（v153–v154，2026-12-14）

**v153**（`boot-v153-multisess-uncached-20261214.img`，SHA-256 `79d36c46b3030de667f216796452135e8d4f136c1ab17d4e2a8f9006bf8e5638`）：

1. **IRIS2 多会话**：`Iris2Session sessions[6]` + 单调 `next_sid` + `r.sid` 严格路由（完成事件按 sid 回投，不再是「只有一路」的实现）；容量按并发重算 `kMaxL3=1024` / `kMaxMappings=512` / `kMaxDmaSlots=256`；
2. **`pmap_cache_attributes` fail-closed 门禁**：`MapSurfaceIovaThunk` 逐 4 KB 页探测，**只有全部页都是 `VM_MEM_NOT_CACHEABLE` 才跳过** `dc civac`（每面 ~4.5 ms），任一无从判定即照旧刷；开关 `dagu-video-invclean-gate=<1|0>`（默认 1，`=0` 强制 v152 的无条件刷）；
3. **`annexb::CopyFromUncached`**：AVCC→Annex-B 转换直接从未缓存 ring 读，少一次 bounce copy；
4. `video.perf` 拆出独立 `map=` 段（此前映射耗时混在 `dec` 里，看不出是锁还是页表）；
5. **真机**：**3 路 4K 同时并发 1,472 帧 `err=0`**。

**v154**（`boot-v154-lock-split-20261214.img`，SHA-256 `3ac184dc7d243bd0923431b2a6fc782948a76d196efa457683564ec760bd3ba1`）：

1. **`OpenSession` 两阶段拆锁**：`OpenBegin` / `StageSessionBuffers` 在**锁外**完成 ~220 MB 分配，`OpenFinish` / `CommitSessionBuffers` 持锁只做 HFI 提交 + SMMU 建表 ⇒ 持锁面从「秒级」缩到「毫秒级」；
2. **`MapSurfaceIovaThunk` 只让 `MapExternalPages` 持锁**（页表写入是唯一必须原子的段）；
3. **`zc pool miss attr` 诊断**：跳过 `dc civac` 前把该 surface 的 `pmap_cache_attributes` 打出来，让「为什么没跳过」变成可判读的一行；
4. **真机实测**：`opens=14`、`peak=3`、**`1903/1903` 帧 100% 零拷贝**、`err=0`、`stray=0`、`mapped=0`；`map` 均值 **66.0 → 11.0 ms（-83.3%）**、峰值 **1038.6 → 184.4 ms（-82.2%）**、`tot` 峰值 **1068.7 → 243.2 ms（-77.2%）**；未跳过的 **25/70** 表面实锤为 `attr=0x2`（cacheable，本来就该刷），`invskip=45/70`。

**10-bit HEVC 调研定论（不改代码）**：21H461 `H264H8.videodecoder` 的 10-bit 枚举字段**只清零、从未赋值**，`SetProperty` 写死 `'420v'` ⇒ 即使 `AppleD5500` 侧支持 P010，苹果栈也不会要 10-bit。**结论：`AppleD5500` 路径 10-bit 不可达，暂缓；若需 10-bit 只能随 M5 的 `VtParavirt` 一起做。**
UBWC 与长稳顺延（UBWC 需 DPU 侧开解码路径 + `IOSurface` 认 tile 布局，收益只是带宽；长稳随 M5 一并观察）。

**通过判据（真机已达成）**：

```
venus sess: opens=14 peak=3 stray=0 mapped=0
venus zc: hits=1903/1903 (100%) err=0 invskip=45/70
venus perf: map_avg=11.0ms map_max=184.4ms tot_max=243.2ms
```

### 2.7 M5 — 硬件编码（路线 A `AppleVideoToolboxParavirtualizationDriver`）✅（M5.0 + M5.1，v155–v159）

> **M5.0 编码规范已定稿（源码实证，无黑盒）**：[`m5-iris2-encode-spec.md`](../../../_work/modules/video/m5-iris2-encode-spec.md)——编码与解码**共用同一套 HFI id 空间与包布局**（`HFI_PACKETIZATION_4XX` 单表），只有 domain/codec 字段与缓冲变体不同；`SESSION_INIT` / 编码缓冲 / 码控属性逐条给了出处。

21H461 调研三条已定案（**不是偏好，是强制**）：

1. **前端原生内置、无 OS 版本门控**：`VideoToolbox` 自带 paravirt 前端，编码侧**不需要**像解码那样同名接管 `AppleD5500`，直接实现 `AppleVideoToolboxParavirtualizationDriver` / `...UserClient`（`services/VtParavirt`）；
2. **entitlement 已经在位**：`videocodecd` 只授权 **paravirt UserClient**，**没有** AVE2 的 UserClient 授权 ⇒ `AppleAVE2Driver` 路线在现用户态栈上根本打不开（这是排除它的硬理由）；`encs` 协议版本 **`,ver=3`**；
3. **硬件能力对得上**：SM8250 `enc=0xb002`，H.264 / HEVC 编码**至 4K@60**（能力矩阵见 §2.8）。

**排期（全部兑现）**：

- ~~**M5.0 — IRIS2 编码引擎**~~ ✅：venc 会话（`HFI_BUFFER_INPUT` 原始帧 + `OUTPUT` 码流 + 码控属性）、`Iris2EncSelfTest`、`video.enctest`——**先脱离苹果栈证明硬件能出码流**；
- ~~**M5.1 — `VtParavirt` 服务接入**~~ ✅（v155–v159，见 §2.7.1）：按 `,ver=3` 实现 5 selector、把 `videocodecd` 的编码会话落到 IRIS2 venc；
- **回退**：`AppleAVE2Driver` **仅**在 paravirt 被平台门控挡死时启用，且需额外 sandbox 授权（**未启用，也不需要**）。

**可选**：VP9 解码（`vp9d`，8/10-bit，见 §2.8 能力表 **P2**）。

### 2.7.1 M5.1 收官（v155–v159，真机全绿）

**分层**（与解码侧同构，`ARCHITECTURE.md` §4.2 分层铁律不变）：

| 单元 | 职责 |
|---|---|
| `services/VtParavirtWire.{h,cpp}` | `vtpv` 48 B 头、`para` TLV、bplist 读写（`BplistWriter`，`kMaxNodes=64`）、AVCC/HVCC 转换、`Eemt` 0x10 分片与 `,sbf` 原子树；纯逻辑、零 IOKit |
| `services/VtParavirtCore.{h,cpp}` | **纯 C++ 协议状态机**（`encs/decs/+enc/eset/ecop/esup/esta/epfr/efrm/ecfr/einv/-enc/Bye!`）；硬件通过 `VtParavirtHostOps` 纯 POD 函数指针表注入（`enc_open/enc_encode/enc_flush/enc_close/map_surface_nv12/send_to_guest`）；零 STL/零静态构造器，`sizeof ≈ 25 KiB` 由 `IOMalloc()` 承载（避开 XNU 16 KiB 类体上限） |
| `services/VtParavirtService.{h,cpp}` | IOKit 壳：两个 `OSMetaClass`、5 selector（0 buffers / 1,2 register,deregister UUID / 3 message / 4 drained）、`IOSharedDataQueue` 256 KiB、`IOSurface → NV12` 视图、OPP 升档；**与 `AppleD5500` 共用一把 `dagu_video_hw_lock()`**（锁序固定 `client lock → hw lock`） |
| `core/Iris2Device.*` | 新增 `EncodeConfig.h264_profile` 透传（`eset ProfileLevel` → HFI `EncodeSetProfileLevel`，Baseline/Main/High，HEVC 忽略） |

**逐版要点**：

- **v155**：服务骨架 / 归档拆分（`libDaguVideoService.a` 变 2 TU、2 条 `__mod_init_func`，脚本门禁随之改成「逐 TU 一条 + 总数 = 16 B」）；`dagu-video-enc` / `-hevc` / `-max` 三个 boot arg + `video.encpublish`，弱符号四件套（`..._config/_publish/_published/_stats`）经 `DaguVideoEntry.cpp` 接入控制台；
- **v156**：`AppleD5500` sel1 `DestroyDecodeDevice` 契约修正——`primaryBufferCount` **必须报 0**（此前遍历 `pool_[].valid` 会把 `kBitstreamSlot=0x80` 当成主缓冲上报，宿主 `BufferPool::releaseBuffer` 直接 `EXC_BAD_ACCESS`；实机 `videocodecd` / `mediaplaybackd` 两次 SIGSEGV 实锤）；
- **v157**：参数集每类型 2 → **4 槽**（多 SPS 真实码流不再被 `kErrTooManyParams` 打死）；`eset` / `ecop` 每会话前 32 条诊断；`eset ProfileLevel` 透传；
- **v158**：`esup` 补齐 **10 键**（guest 端的 `_vtCompressionSessionIsPropertyHandledByVideoEncoder` 只认 `esup` 里列出的键，漏列直接本地回 `-12900`）；`efrm` 诊断从「前 8 帧」放宽到前 8 + 每 30 帧采样；`guest-reply` 与 `Eemt` 应答单独计数（`eemt_rep`）；
- **v159**：补齐 **`epfr`**（`0x65706672`，`_ParavirtualizedVideoEncoder_PrepareToEncodeFrames`）——H.264 的 `configureCompressionSession` 不做预热，首帧才懒触发，漏接即被 `default:` 回 `-12908` ⇒ 首帧 `efrm` 被跳过 ⇒ WebCodecs `ts=0` 丢帧 + `EncodingError`；有效会话回 `,err=0`、失效/未知 `-12903`；`default:` 补限频 `unknown`（≤16 条）留证据。

**通过判据（真机已达成，`v159`）**：

```
[vid] service=VtParavirt published=1 opens=N active=M frames=504 err=0
[vid] service=AppleD5500 published=1 ... frames=2136 err=0     # 编解并存
venus hfi: timeouts=0
```

WebCodecs `quality` 对照 7/7 用例 **全 10/10（`ts=0` 零丢帧）**；长序列 1080p H.264 **90/90（~13.8 fps）** / HEVC **90/90（~13.6 fps）**；`VideoDecoder` 硬解闭环 90/90；MediaRecorder 720p/1080p H.264 全通。

**已知观察点（不阻塞）**：① `latencyMode:'realtime'` 的编码请求被 Apple `VideoProcessing` 私有 `ftvc` 路由接走，paravirt 会话收不到（默认 `quality` 不受影响）；② 连续 25 s 1080p `VideoDecoder` 无限循环后 `WebKit.GPU` 3.0 GB + `videocodecd` 1.27 GB 被 Jetsam，待查是否 `IOSurface`/`CVPixelBuffer` 未及时释放。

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

### 3.1 媒体域目录（`package/drivers/{Audio,Video}`）

```
package/drivers/
├── Audio/          DaguAudio 全栈（amp/ board/ dsp/ ipc/ kernel/ usb/ userland/ tests/；
│                   用户态 HAL = userland/，内核服务 = kernel/）
└── Video/          本包
    ├── core/       Iris2Power / Iris2Pas / Iris2Smmu / Iris2BufferCalc / Iris2Device
    │               / Iris2SessionRunner / DaguVideoEntry（硬件、会话调度与控制台）
    ├── hfi/        Iris2HfiPacket / Iris2HfiQueue（纯逻辑，可 host 单测）
    ├── codec/      AnnexBConverter.* / SpsParser.* / VideoCodecCaps.h / H264/ / HEVC/
    ├── services/   AppleD5500 服务（M2，独立归档 libDaguVideoService.a）+ M5 `VtParavirt`
    ├── include/    跨层契约与常量（AppleD5500Abi.h / Iris2Regs.h / Iris2HfiTypes.h / Iris2FirmwareBlob.h）
    ├── firmware/   13 段 venus 固件（946,028 B，`.gitignore` 全忽略）
    └── tests/      host 单测 10 套（9,455 checks）+ run-host-tests.sh
```

`Camera/` **暂不创建**：camera 域（`cam_jpeg_enc` 等）当前无代码，等真正动工再开目录。

### 3.2 构建脚本（`scripts/dagu/`）

| 脚本 | 作用 |
|---|---|
| **`dagu-media-video.py`** | 视频内核包：汇编 `core/ hfi/ codec/ include/`、生成 `DaguVideoFirmwareBlob.S`、产出 `libDaguVideo.a`（**由 `dagu-video.py` 更名而来**） |
| **`package/drivers/Video/build.mk`**（已取代旧 `dagu-media-video-service.py`） | 2026-12-16 统一按「1 目录 = 1 `.a`」接入 `scripts/dagu/dagu.mk`：调用 `scripts/dagu/dagu-media-video.py` 将硬件核心与 `services/{AppleD5500,VtParavirtService}.cpp` 合并产出单一 `libDaguVideo.a`，仍通过 `scripts/dagu/macho_gate.py` 逐 TU 守卫硬件层 0 静态构造器、服务层恰 2 条 |
| `package/drivers/Audio/build.mk` | 音频包主构建（内核服务 + `dsp/ ipc/ amp/` 等源，经 `scripts/dagu/dagu.mk`） |
| `scripts/dagu/userland/build-dagu-media-audio-hal.py` | 音频 HAL 用户态组件（`DaguAudio.driver` + CDHash/trust 清单） |

命名规则：媒体域脚本统一 `dagu-media-<domain>[-<component>].py`。旧名 `dagu-video.py` 已废弃。

### 3.3 编码规范

- **类型一律取 [`package/core/Common/types.h`](../../core/Common/types.h)**：`UINT8/UINT16/UINT32/UINT64`、`INT32`、`BOOL`、
  `VOID`、`CHAR8`、`ADDRESS`；例外只有 IOKit 虚函数覆盖与 `extern "C"` XNU 签名，且须就近注释（`AGENTS.md` §3.1）；
- **freestanding C++17**：零 STL、零异常、零 RTTI、**零静态构造器**（单测有静态断言把关）；
- 日志一律 `LOG_VERBOSE/DEBUG/INFO/WARN/ERROR/ALWAYS(TAG, SUB, …)` 且先在 `DebugTags.def` 注册，**禁止裸 `kprintf`**；分级瘦身口径 **`INFO` 极简（关键启动/会话里程碑 + 错误）/ `DEBUG` 细节 / `VERBOSE` 高频**。Video 包暂用自带的 `Iris2Device::Log()`（INFO，始终打印）与 **`Iris2Device::LogDebug()`（DEBUG，仅 `dagu-video=<mask>` bit2 打印）** 两个入口，语义与上表一致：`services/VtParavirtService.cpp` 把 core 的逐属性（`eset`/`ecop`）、逐帧（`efrm #n`）、逐应答（`guest-reply`）协议追踪统一降为 DEBUG，`enc_open`/`enc_close`/`-enc`/`ecfr`/`einv` 与所有 drop/失败保留 INFO；
- `hfi/` 与 `codec/` 不 include 任何 IOKit 头（host 单测能跑的前提）；`core/` 不 include `services/`。

---

## §4 风险 / 缺陷表

| # | 风险 / 缺陷 | 影响 | 对策 | 状态 |
|---|---|---|---|---|
| R1 | ~~固件未提取~~ | ~~M1 完全阻塞~~ | 13 段已入库并 `.gitignore` 护栏 | 🟢 已消除（2026-12-13） |
| R2 | **`IOSurface` seed 不递增** ⇒ Metal 桥 `uploadSurface` 早退（`OfflineMetalFrontend.mm:311`） | 画面卡住但解码器「在跑」，最易误判成 SMMU/寄存器问题 | 交付前 `MarkDirty()`（`device_lock`+`device_unlock` 一对）推进 seed；判据行打 `seed=`；host 测试覆盖「同 seed 跳过、递增上传」 | 🟢 **v152 已实现（零拷贝/回拷两条路径都刷）** |
| R3 | **GDSC 顺序搞反**（先 `mvs0` 后 `mvs0c`） | Venus 起不来，误报成 `invalid setting for UC_REGION` | 顺序写死在 `core/Iris2Power.cpp`，并回读两个 GDSC 再继续 | 🟢 真机验证顺序正确 |
| R4 | **secure SID 误用**（`0x2104`/`0x2101`/`0x2103`） | SMMU fault 且**无法恢复**（无 TZ 授权） | 只用 `0x2100` + 掩码 `0x400`；SID 在 `include/` 里是常量不是字面量 | 🟢 真机 CB=71 无 fault |
| R5 | **carveout 在未声明的 bank 0** | 有人误以为 `0x86e00000` 可被 `alloc` | 架构 §2.1 明确「记录不是分配器输入」；与 GPU `kZapPhys` 同构 | 🟢 已记录 |
| R6 | **GIC cell 数写错**（stock 3-cell vs 本树 4-cell） | 中断挂到错行 → 永远收不到 | dagu.dts 已写 4-cell `<0 0xae 4 0>` 且 `dtc` 通过 | 🟢 已消除（INTID 206 实收） |
| R7 | **HFI 版本写死常量** | 换固件立刻崩 | 版本从 `HFI_PROPERTY_SYS_IMAGE_VERSION` 问，不硬编码 | 🟢 已定（已取到真串） |
| R8 | 本板 `vsync=60` 策略 vs 面板原生 120 Hz | 24/30 fps 内容 3:2 抖动 | 现值是**策略**不是限制：`board.toml` 保留 `vsync=60`（保守时钟下稳帧），注释写明可随时改回 `vsync=120` | 🟡 策略待定（M4 已通，不影响验收） |
| R9 | `HFI_PROP_DECODE_ORDER_OUTPUT` 未必被本固件支持 | B 帧输出顺序需用户态重排 | M3 未发该属性（含真 B 帧的 1080p60/4K 全通，暂不需要）；**先读 caps 再决定，不盲发** | 🟡 未启用（有异常再开） |
| R10 | `dts/dagu.dts` 的定位规则是「只放内存节点」（`AGENTS.md` §3） | 视频 MMIO 节点与该规则有张力 | 四个节点**全 `disabled`**，行为零变化；M3 绑定已完成且未改落点 | 🟢 已记录（见 §6 D5） |
| R11 | **`GET_PROPERTY(BUFFER_REQUIREMENTS)` 打崩固件**（`SYS_ERROR 0xdeadbead`） | 触发后只能重启链路 | 内部缓冲 Host 侧算（`core/Iris2BufferCalc.h`）；`SYS_ERROR` 必 dump SFR | 🟢 v130 修（V5/V7） |
| R12 | **split-mode DPB 假设错**：单 `OUTPUT` 只认 `NV12_UBWC` | 线性 NV12 直接被拒 | `OUTPUT`=`NV12_UBWC` + `OUTPUT2`=线性 + `MULTI_STREAM`（V3） | 🟢 v130 修 |
| R13 | 最小分辨率 **96×96**（不是 64×64） | 小流触发 `0x1008` | 自测流 128×128，闸门写死 96×96 | 🟢 v130 修 |
| R14 | **`kRingRecordCount` 不是 2 的幂**（真机 63，早期记 16） | 用 `& (count-1)` 会当场错槽，客户端读错记录 | 一律 `frameIndex % kRingRecordCount`；`static_assert` + host 测试锁死 63 | 🟢 v149/v151 修 |
| R15 | **AVCC 帧内起始码碰撞**（260–515 B 的 NAL 长度前缀里现 `00 00 01`） | 扫描式 AVCC→Annex-B 转换会把长度字节当起始码，随机坏帧（只在特定长度偶发，最难查） | 改**按 NAL 长度切片**输出，不做扫描替换 | 🟢 v147 修 |
| R16 | **L3 表按「寿命上界」分配** ⇒ 第 4 路 4K 会话 `kErrTableFull` | 多路并发在第一组面之后直接失败 | `Unmap` 回收空 L3，`kMaxL3` 改为并世上界（1024）+ `kMaxMappings=512`/`kMaxDmaSlots=256` | 🟢 v152 修 |
| R17 | 每面 ~4.5 ms **无条件 `dc civac`**（surface 页常常本就不可缓存） | 4 路 4K 时映射时间被刷 cache 主导 | 逐页探 `pmap_cache_attributes`，**全页不可缓存才跳过**（fail-closed）；`dagu-video-invclean-gate` 开关 | 🟢 v153 修（invskip 45/70） |
| R18 | **持锁做 ~220 MB 分配** ⇒ `OpenSession` 串行化，`map` 峰值 1038.6 ms | 多路打开时整机卡顿、帧率掉 | 两阶段拆锁（锁外 `StageSessionBuffers`，持锁只 `CommitSessionBuffers`）+ `MapSurfaceIovaThunk` 只让 `MapExternalPages` 持锁 | 🟢 v154 修（峰值 184.4 ms，-82.2%） |
| R19 | **10-bit 在 `AppleD5500` 路径不可达**（`H264H8` 的 10-bit 枚举字段只清零、`SetProperty` 写死 `'420v'`） | 做 P010 也是白做 | 已定论：10-bit 暂缓，需则随 M5 `VtParavirt` | 🟢 已定论（2026-12-14） |
| R20 | **RPMh 双 Active TCS 抢槽**（Audio 占 TCS 1、USB 占 TCS 0，Video 再抢就撞） | 投票超时/丢票，表现为随机掉频 | 统一用 `package/soc/Qcom/rpmh/DaguRpmh`：双 TCS 仲裁，全忙**不写**并返回 `-EBUSY` | 🟢 v150 修（三模块共用） |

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
| GDSC 独立节点 | 两个 GDSC 是 videocc 的子域（`0xabf0bf8` / `0xabf0d18`），驱动直接通过 videocc 窗口操作，与 `package/drivers/Power` 对 PMIC 的做法一致 |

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
| D7 | ~~统一媒体目录 `package/Media/{Audio,Video}/`~~（**2026-12-17 整仓重整后为 `package/drivers/{Audio,Video}/`**，保留作历史决策），**不建 `Camera/`** | 音频与视频同属 media 域，统一命名便于脚本/构建对齐；camera 无代码，空目录只会误导 |
| D8 | 内部缓冲 `SCRATCH`/`SCRATCH_1`/`PERSIST_1` **Host 侧计算** | 固件以 `SYS_ERROR 0xdeadbead` 拒绝 `BUFFER_REQUIREMENTS`；Host 算反而更可控、可单测 |
| D9 | HFI 队列内存用 **`Device-nGnRnE` 非缓存** | 固件按物理地址直写队列；缓存一致性交给映射属性而不是手动 `dc` |
| D10 | 线性 OPB 用高通官方 **`COLOR_FMT_NV12_128`**，不自造几何 | 官方几何是固件校验 FTB `alloc_len >= VENUS_BUFFER_SIZE(NV12_128)` 的唯一口径；手写布局在 4K 上必被拒或撕裂 |
| D11 | 零拷贝走 **SMMU Dummy-Page**（尾部黑洞页 + 1 页常驻 4 KB `DummyPagePa`），不满足 6 规则**整帧回退 memcpy** | IRIS2 的 NV12_128 尺寸恒 ≥ surface 可见区，靠黑洞页把 IOVA 窗口补齐最省事；不猜、不部分映射，失败可回退 |
| D12 | 缓存维护 **fail-closed**：逐页探 `pmap_cache_attributes`，全页 `VM_MEM_NOT_CACHEABLE` 才跳过 `dc civac` | 跳过是优化、刷是正确性；判定不了就必须刷（v154 实测 70 面里 45 面真能跳过） |
| D13 | 编码走 **paravirt**（`AppleVideoToolboxParavirtualizationDriver`），不上 `AppleAVE2Driver` | `videocodecd` 只授权 paravirt UC，AVE2 UC 无授权 ⇒ AVE2 路线打不开；`encs ,ver=3` 是唯一入口 |
| D14 | 服务层**允许 1 条静态构造器**，但要独立归档 | IOKit 服务需要 C++ 静态初始化；与硬件层「零静态构造器」门禁分开管，门禁不放松 |

---

## §7 与其它包的交界（只列接口，不重复架构文档）

| 对方 | 我们要给的 | 我们要拿的 |
|---|---|---|
| `package/drivers/Audio` | 无（不共享代码），共享 `scripts/dagu/dagu-media-*.py` 命名与构建约定 | 真机 bringup 调试手法（USB CDC 命令、host 单测骨架） |
| `package/drivers/Adreno650` | 无（不共享代码） | PAS/SCM 调用样板、`.incbin` 嵌入法、ISR "不打日志"教训 |
| 显示（`dpu-scanout=2`） | NV12 `IOSurface` + fence | 直扫 + `disp_dir == disp_ret` 判据 |
| Metal 桥（只读） | 递增 seed、`dc civac`、按 fence 排队 | `NativeMetalYCbCr` 做 YCbCr→RGB（并发 3） |
| `NativeUfs` SMMU | 只用 SID `0x2100` | 复用现有 stage-1 抽象，**不另建第二套 SMMU** |

---

## §8 下一步（按序）

1. ~~v130 收口 M1~~ ✅（128×128 PASS，v136）；~~v137 收口 M1.5 1080p~~ ✅；~~M2 `AppleD5500` 服务~~ ✅（v145）；~~M3 真实码流/OPP/4K~~ ✅（v151）；~~M4 零拷贝直出~~ ✅（v152）；~~M4.5 多会话/拆锁~~ ✅（v154）；~~M5.0 IRIS2 编码引擎 + `video.enctest`~~ ✅；~~M5.1 `VtParavirt`（`,ver=3`）~~ ✅（v155–v159，WebCodecs 10/10 零丢帧）；
2. **`latencyMode:'realtime'` 的 `ftvc` 路由**（当前唯一功能性缺口）：WebCodecs `realtime` 请求被 Apple `VideoProcessing` 私有 `ftvc` 通道接走，paravirt 会话收不到；需逆 `ftvc` 的 UserClient/selector 再决定是否接；
3. **长稳与资源回收**：25 s 1080p 无限循环后的 `WebKit.GPU` 3.0 GB + `videocodecd` 1.27 GB Jetsam——先量 `IOSurface`/`CVPixelBuffer` 的持有链（`Eemt` `,sbf` 原子树、`Epba` 出去的 pixel buffer 属性），必要时加引用计数自检；
4. 顺延项：UBWC（DPU 解码路径 + `IOSurface` tile 布局，收益是带宽）、10-bit/P010（`AppleD5500` 已定论不可达，只能随 paravirt 一起做）、解码侧错误恢复（`SEQ_CHANGED` 抖动、看门狗恢复）、VP9 解码（P2 可选）。

---

## §9 变更记录

> **历史路径口径**：下表条目里的旧包名/旧目录名（`Media/`、`Media/Video/`、顶层 `Video/`、`Common/`、
> `Common/DebugUtil/`、`_Qcom/`、`Board/dagu/`、`Display/`、`UsbDagu/`、`Audio/hal/`）与旧脚本/旧补丁名
> （`dagu-gpu-*.py`、`dagu-gpu-bringup-register.patch`、`dagu-video-register.patch`）都是**整仓重整前的口径**
> （文中标了「历史路径」的一律同此），仅供追溯；现行落点见 §3.1/§7，早启补丁统一为
> `patches/xnu/dagu-board-bsd-init.patch`。

| 日期 | 变更 |
|---|---|
| 2026-12-13 | **M0 建档收口**。① `ARCHITECTURE.md` 新建（链路 / 8-selector 契约 / IRIS2 硬件 / 数据通路 / 判据 / 目录分层；v130 起目录改为 §3 统一媒体布局）；② 本文件新建（§0 现状 / §1 固件阻塞 / §2 五个里程碑与判据 / §3 十条风险 / §4 DT 验证记录 / §5 六条决策 / §7 下一步）；③ `firmware/.gitignore`（`*.mdt` `*.b*` `*.mbn` `*.elf` `*.bin` + 全忽略 + 白名单）与 `firmware/README.md`，`git check-ignore` 逐文件实测；④ `dts/dagu.dts` 纯新增 135 行：`pil_video_region@86e00000`（5 MiB no-map）+ `videocc@abf0000` / `vidc@aa00000`（`interrupts = <0 0xae 4 0>`）/ `qcom,venus@aab0000`（PAS 9），全部 `disabled`，`dtc` 1.8.1 零告警；⑤ `_work/modules/media/` 设计文档与 `_work/index.md` 登记。 |
| 2026-12-13 | **M1 内核骨架 + XNU 编译链接通过**。① `core/Iris2Power.{h,cpp}`（`mvs0c→mvs0` GDSC、GCC/VideoCC 复位时钟、HPG 6.1.2 下电）、`core/Iris2Pas.{h,cpp}`（PAS 9 `0x86e00000` 5 MiB，支持 split `.mdt+.bXX` 与单文件 `.mbn`）、`core/Iris2Smmu.{h,cpp}`（`apps_smmu@15000000` SID `0x2100` 私有 translating CB + 32-bit IOVA 窗口避开 >4 GiB 截断）；② `core/Iris2Device.{h,cpp}`（Boot/`CTRL_STATUS`/SFR/INTID 206+轮询/HFI 会话状态机/`SEQ_CHANGED` 重算）、`codec/H264/Iris2SelfTest.{h,cpp}`（内置 H.264 I_PCM IDR 自测流）、`core/DaguVideoEntry.{h,cpp}`（`dagu_video_late_start` + `dagu_video_handle_command` `video.*`）；③ `hfi/Iris2HfiPacket.*` + `hfi/Iris2HfiQueue.*`、`include/Iris2FirmwareBlob.h`、`board.toml` `[kernel].archives`、`configs/dagu_defconfig` `force_load`、`DaguDisplayGlue.cpp` & `DaguUsbCdc.cpp` 弱符号接入；④ 宿主机 4 套件 **1,667/1,667 checks PASS**（ASan+UBSan 全绿，0 静态构造器），真实 XNU SDK `build-all.sh kernel` **exit 0 / 0 warning**，`libDaguVideo.a`（784,880 B，10 成员）强定义链接入 `kernel.macho`（`fdb0ed1d…`，+104 KiB）。 |
| 2026-12-13 | **v129 真机 bringup 全通**。① 固件 13 段（`venus.mdt` + `b00..b10` + `b19`，**946,028 B**）入库并 `.gitignore` 实测 IGNORED；② `video.bringup` 323 ms 打通：GDSC `mvs0c→mvs0` → `apps_smmu` **CB=71**（SID `0x2100`）→ PAS 9 → `Device-nGnRnE` 队列 → GIC **INTID 206** → `SYS_INIT_DONE` **2 ms**（`err=0, props=77`）→ 固件版本 `"…VIDEO.VPU.1.0-00113-PROD-1…:CRM"` → `SESSION_INIT_DONE sid=1 err=0`；③ `video.selftest` 于 `ConfigureDecode()` 定位 5 处协议差异（最小分辨率 96×96、`FRAME_SIZE` 属 INPUT、`OUTPUT` 仅 `NV12_UBWC` 需 split-mode DPB、解码器不发 `FRAME_RATE`、`BUFFER_REQUIREMENTS` 触发 `SYS_ERROR 0xdeadbead`）。 |
| 2026-12-13 | **v130 文档同步（M1 closure 计划）**。① 全量路径迁移到 **`package/Media/Video/`**（历史路径），`kernel/` → **`core/`**，`dagu-video.py` → **`dagu-media-video.py`**；② 新增 §3「代码布局、构建与编码规范」（统一 `package/Media/{Audio,Video}`、`scripts/dagu/dagu-media-*` 命名、`package/core/Common/types.h` + freestanding C++17 + 零 STL/零静态构造器）；③ §1 固件由"阻塞"改为"已解决"并记录 13 段/946,028 B；④ §2.2 增补 **v130 V1–V8 待办清单**（128×128 自测、`FRAME_SIZE`、split-mode DPB、丢 `CONFIG_FRAME_RATE`、Host 侧 `SCRATCH/SCRATCH_1/PERSIST_1`、`dec_codecs`/`enc_codecs`、`SYS_ERROR` dump SFR）；⑤ 新增 §2.8 **IRIS2 全编码能力表 × 21H461**（H.264/HEVC P0、VP9 P2、VP8 P3、MPEG-2 不做、AV1 无硬件、JPEG 属 camera 域）；⑥ 里程碑表扩为 M0–M5（含 M4.5 10-bit/UBWC/长稳）；⑦ 风险表 R11–R13 新增（`0xdeadbead`、split-mode DPB、96×96 下限），R1/R3/R4/R6 关闭；⑧ 决策 D7–D9 新增（统一媒体目录、Host 侧缓冲计算、`Device-nGnRnE` 队列）。 |
| 2026-12-13 | **M1 + M1.5 收官（真机实证）**。① **v136**：128×128 H.264 I_PCM 自测 `SELFTEST PASS`，`y_crc=0x8793c1c7` / `uv_crc=0x68a14dc6`（与 `ffmpeg` bit-exact）、`252 ms`、0 fault/0 timeout；② **v137**：1920×1080 真实压缩 H.264 Constrained Baseline Level 4.0（`7,070 B` SMPTE bars）经 `kIOMemoryPageable` + `Iris2Smmu::MapScatter`（1 GiB L3 / 批量 cache clean / IOVA 复用）`SELFTEST PASS`，`y_crc=0xe2eeaa67`（2,073,600/2,073,600）、`uv_crc=0xb0d6c6a4`（1,036,800/1,036,800）、`reason="ok (bit-exact)"`、`520 ms`、`last_err=0x0`、`irq 20/20`、`Stop -> ReleaseResources -> CloseSession` 干净收尾，128×128+1080p 背靠背零泄漏；③ 里程碑表 M1 转 ✅ 并新增 **M1.5** ✅；④ M2/M4 21H461 静态规格定稿（`_work/modules/video/m2-apple-d5500-spec.md`、`m4-iosurface-nv12-spec.md`），**下一焦点 M2（`AppleD5500`）**。 |
| 2026-12-13 | **M2 收官（v138–v145，真机）**。① `services/AppleD5500` + `AppleD5500UserClient` 双归档落地：`libDaguVideo.a` 保持 **0 静态构造器**，新增 `libDaguVideoService.a`（单成员 `AppleD5500.o`，唯一 `__GLOBAL__sub_I_AppleD5500.cpp`），由 `scripts/dagu/dagu-media-video-service.py` 构建，两者强符号链进 `kernel.macho`；② **发布时序**：`dagu-video=1` 时 `dagu_video_module_init()` 在 `bsd_init` 早期 bring-up 后调 `dagu_video_service_publish()`，`AppleD5500` 早于 `mediaplaybackd` 出现在 IORegistry，并与 Display 解耦；③ `DaguVideoSurface` 13 条 `IOSurface` 符号 **8 字节序言校验**绑定（`kernel.macho` 零导出）；④ `sel7` `setAsyncReference64` + 6 参数 `sendAsyncResult64`（`args[2]=rec_slot`，kext 对它无掩码）；⑤ `kRingRecordCount` 确认为 **63**（非 2 的幂，`% 63`）；⑥ 交付前 `MarkDirty()` 推进 seed（R2 关闭）。 |
| 2026-12-13/14 | **M3 收官（v146–v151，真机）**。① `codec/SpsParser` + `codec/VideoCodecCaps.h` 真实 SPS 准入：H.264/HEVC 8-bit 4:2:0 至 4K@60 放行、10-bit/8K 精准拒回软解；② **v147** 修复 260–515 B AVCC 帧起始码碰撞（改按 NAL 长度切片）；③ **v150** 共享 `package/soc/Qcom/rpmh/DaguRpmh`（双 Active TCS 0/1 仲裁，Audio/USB/Video 共用，全忙不写返回 `-EBUSY`）；**v150–v151** IRIS2 **4 档双轨 OPP**`240/338/366/444 MHz`（`mmcx+mx`）+ `kona` `msm_vidc_calc_freq_iris2` 自动升降频 + `video.opp`；④ `kRingRecordCount` 扩至 **63 槽**、`video.perf` 逐阶段微秒打点；⑤ 真机 **720p60 / 1080p60（含真 B 帧）/ 4K30 / 4K60 全通**。 |
| 2026-12-14 | **M4 收官（v152，真机）**。① 线性 OPB 换高通官方 `COLOR_FMT_NV12_128`（`ALIGN(w,128)` / `ALIGN(h,32)` / `ALIGN((h+1)/2,16)`）；② SMMU **Dummy-Page 零拷贝**：`PlanZeroCopyNv12_128` 6 条安全规则 + 1 页常驻 4 KB `DummyPagePa` 填黑洞，任一不满足**整帧回退 memcpy**；`dagu-video-zc` 默认 1；③ `Iris2Smmu::Unmap` 回收空 L3（`kMaxL3=1024`/`kMaxMappings=512`/`kMaxDmaSlots=256`），消除第 4 路 4K 的 `kErrTableFull`；④ sel0 传递 coded 尺寸，消除首帧 570 ms 重建；⑤ 真机 Safari 4 路（含 90 Mbps 4K30、4K60）**1,798 帧 `zc hits=1798/1798 (100%)`、`copy=0/0us`、`err=0`**。 |
| 2026-12-14 | **M4.5 收官（v153/v154，真机）+ M5 立项**。① **v153**（`79d36c46…f8e5638`）IRIS2 多会话（`sessions[6]`、单调 `next_sid`、`r.sid` 严格路由）+ `pmap_cache_attributes` fail-closed `dc civac` 门禁（`dagu-video-invclean-gate`）+ `video.perf` 拆 `map=` + `annexb::CopyFromUncached`；3 路 4K 并发 1,472 帧 `err=0`；② **v154**（`3ac184dc…bd3ba1`）`OpenSession` **两阶段拆锁**（`OpenBegin`/`StageSessionBuffers` 锁外 ~220 MB，`OpenFinish`/`CommitSessionBuffers` 持锁只做 HFI/SMMU）+ `MapSurfaceIovaThunk` 只让 `MapExternalPages` 持锁 + `zc pool miss attr` 诊断；`opens=14 peak=3`、**`1903/1903` 帧 100% 零拷贝**、`err=0`、`stray=0`、`mapped=0`，`map` 均值 **66.0→11.0 ms（-83.3%）**、峰值 **1038.6→184.4 ms（-82.2%）**、`tot` 峰值 **1068.7→243.2 ms（-77.2%）**，未跳过 25/70 面实锤 `attr=0x2`（`invskip=45/70`）；③ **10-bit 定论**：`H264H8` 10-bit 枚举字段只清零、`SetProperty` 写死 `'420v'` ⇒ `AppleD5500` 路径不可达，暂缓；④ **下一焦点 = M5 硬件编码**，路线 A `AppleVideoToolboxParavirtualizationDriver`（`videocodecd` 仅授权 paravirt UC、`,ver=3`、SM8250 `enc=0xb002` 至 4K@60），排期 M5.0 编码引擎 + `video.enctest` → M5.1 `VtParavirt`；⑤ 里程碑表 M2/M3/M4/M4.5 转 ✅、M5 标为下一焦点。 |
| 2026-12-15 | **M5.0/M5.1 收官（v155–v159，真机全绿）**。① **M5.0**：IRIS2 `venc` 编码引擎 + `Iris2EncSelfTest` + `video.enctest`（H.264 128×128/1080p、HEVC、`NV12_128` stride）；② **M5.1** 分层落地：`VtParavirtWire`（`vtpv` 头/para/bplist/AVCC/`Eemt` 分片）、`VtParavirtCore`（纯 C++ 状态机，`VtParavirtHostOps` POD 注入，~25 KiB 走 `IOMalloc`）、`VtParavirtService`（两个 `OSMetaClass` + 5 selector + 256 KiB `IOSharedDataQueue` + `IOSurface→NV12`），与 `AppleD5500` 共用 `dagu_video_hw_lock()`（锁序 `client lock → hw lock`）；③ 归档 `libDaguVideoService.a` 变 **2 TU / 2 条 `__mod_init_func`（16 B）**，脚本门禁改为逐 TU 一条 + 总数断言；④ **v156** 修 `AppleD5500` sel1 `primaryBufferCount` 必须报 0（误报 `kBitstreamSlot=0x80` ⇒ 宿主 `BufferPool::releaseBuffer` `EXC_BAD_ACCESS`，实机两次 SIGSEGV 实锤）；⑤ **v157** 参数集 4 槽淘汰 + `eset/ecop` 诊断 + `ProfileLevel` 透传 HFI；**v158** `esup` 10 键、`efrm` 周期性采样、`guest-reply`/`eemt_rep` 计数；**v159** 补齐 `epfr`（H.264 首帧丢帧唯一根因）；⑥ 真机 `v159`：WebCodecs H.264/HEVC 7/7 **全 10/10、`ts=0` 零丢帧**，长序列 1080p 各 90/90，`VideoDecoder` 闭环 90/90，MediaRecorder 720p/1080p 全通，内核 `VtParavirt frames=504 err=0` / `AppleD5500 frames=2136 err=0` / `HFI timeouts=0`；⑦ 门禁扩到 **12 套 / 11,049 checks**（新增 `test_vtparavirt_core`/`test_vtparavirt_wire`），并完成一次日志分级瘦身（`INFO` 只留里程碑/错误，逐属性/逐帧/逐应答降 `DEBUG`，由 `dagu-video` bit2 门控）。 |
| 2026-12-16 | **目录与构建体系收口（`72b02b3`）**：按「1 个一级目录 = 1 个 `.a`」规范从 `package/Media/Video/`（历史路径）迁回顶层 `Video/`（现 `package/drivers/Video/`）；原 `dagu-media-video-service.py` 合并进 `package/drivers/Video/build.mk` + `dagu-media-video.py` 产出单一 `libDaguVideo.a`（硬件层 0 ctor / 服务层 2 ctor 门禁不变）；`boot-mk-build-20261216-1721.img` 实机确认 `booted=1 sys_init=1 AppleD5500/VtParavirt published=1 err=0`。 |

# dagu 基础驱动计划（2026-11-30 重写）

> 只保留**当前仍然成立**的路线。GPU 已冻结（`docs/gpu-re/00-STATUS.md`），显示/触控/背光是主线；音频/视频/Metal 是「桌面之后」的事。
> 状态以 `_work/modules/*/status.md` 为准，本文件只回答「还剩什么、依赖谁、优先级」。

## 0. 总览

| # | 驱动/能力 | 现状 | 前置 | 优先级 |
|---|---|---|---|---|
| ① | 显示 → **进 SpringBoard 桌面** | 苹果 logo 已上屏；`accepted=4` 次 copy 后停住 | `--skip-setup` + `--no-auto-dim` + `lite=2` + `display-scale=2` 确认到位 | **P4-A，最高** |
| ② | 背光（KTZ8866 @ I2C 0x11） | 未开始（面板走默认亮度） | 桌面可见后 | P4-B |
| ③ | 触控（Himax SPI） | 未开始（进桌面后必需） | QUPv3 SPI + Himax 协议 | P4-C |
| ④ | GPU / Metal（A650） | **冻结**：卡在 GPU SMMU 安全侧（TZ/PIL） | 安全侧证据 | 不开（见 §1） |
| ⑤ | 音频（CS35L41 / ADSP） | 未开始 | 先有 addon 交付链 | 低 |
| ⑥ | 视频编解码 | 未开始，参照 sheng 的半虚拟化 VideoToolbox 路线 | ③④ 之后 | 低 |
| ⑦ | NPU | 本 OS 镜像无 ANE kext ⇒ 不阻塞 | — | 不做 |

## 1. GPU 为什么冻结（不要顺手重开）

- 硬件正常（Android 下 `Adreno650v3` 满速）；卡在 **GPU SMMU 数据通路**：UEFI 阶段（我们一行 SMMU 代码没跑）TBU 事务就全超时，绕过翻译写物理地址也不完成。
- AP 侧（UEFI + XNU）能写的寄存器全试过（28 个变量），剩下一步在安全侧（TZ/PIL，`a650_zap`）。
- **桌面的阻塞不是 GPU**：iOS 窗口服务在 CPU 上合成并写 `IOMobileFramebuffer`（`docs/archive/GPU-KERNEL-NOTES.md`）；GPU 只决定「谁来画」。若后续证实 21H461 桌面必须 GPU 合成，再按重开条件另议。
- 重开条件：能在 TZ/hyp 中读出 GPU SMMU 配置，或拿到安全侧初始化手段。证据链入口 `docs/gpu-re/00-STATUS.md`，实验全文 `docs/gpu-re/05-FINDINGS-20261124.md`。

## 2. 显示 → 桌面（P4-A）

- 现状：帧缓冲 `0x9c000000` 1600×2560 stride 6400 → `GopFramebuffer` → 180 方法绑定 → `stage=10` 发布 → presenter/swap 正常 → 苹果 logo 上屏；`accepted=4`、画面停在 logo。
- 下一步（按序）：
  1. 确认 payload 里 `"skip_setup": true`、`skip_setup_args=["--no-auto-dim"]`、`lite=2`；
  2. 确认 `[adt.chosen.u32] display-scale = 2` 生效；
  3. `CAEnableDeepFramebuffer=false`（需重做 prebuilt `data-21H461.dbr`）；
  4. 取真机完整日志，判卡点是等 GPU 合成还是会话/激活。
- 判据：出现 Home Screen/图标底，且 **30 秒后不熄屏**。
- 细节：`docs/DISPLAY-STATUS.md`、`docs/MENU-LAYOUT.md`；历史逆向证据 `docs/archive/DISPLAY-PORT-NOTES.md`。

## 3. 背光（P4-B）与触控（P4-C）

- 背光：KTZ8866 两颗 @ I2C 0x11（`i2c@a8c000`/`a84000`，WLED 已 disabled）；参考 `AppleARMBacklight` + `GeniI2c`。判据：亮度可变且读写回环一致。
- 触控：Himax SPI（`qupv3_se4_spi`，IRQ 39，reset 100，坐标 0..1600 / 0..2560）；参考 `ShengHidInput` 通用骨架；注意 dagu 是 Himax 而非 Novatek。判据：坐标上报且与 1600×2560 面板对齐。
- 硬件取值见 `docs/HW-INVENTORY.md`、`docs/MEASUREMENTS.md`。

## 4. 音频 / 视频 / Metal（桌面之后）

- **先决条件**：dagu 还没有 addon 交付链（`[payload.runtime]`、`kernel_args` 的 `gpu-addon=1`、`make-gpu-addon.py` 均未接线）。任何用户态插件（音频 HAL、Metal 插件）都先要有这条链。
- 音频：CS35L41×4 + WSA881x + ADSP；iOS 音频栈与 Qualcomm 拓扑不匹配，风险高。
- 视频：sheng 已有「半虚拟化 VideoToolbox」路线可参照，但 VPU 世代不同（Venus），设备侧需重写。
- Metal：`AdrenoMetal`（metal2vulkan）+ Turnip + Darwin KMD；依赖 GPU 解冻。

## 5. 证据与文件

| 主题 | 文件 |
|---|---|
| 硬件清单 | `docs/HW-INVENTORY.md`、`docs/MEASUREMENTS.md` |
| 显示细节 | `docs/DISPLAY-STATUS.md`、`docs/archive/DISPLAY-PORT-NOTES.md` |
| GPU | `docs/gpu-re/00-STATUS.md` → `05-FINDINGS-20261124.md` |
| 存储 | `docs/UFS-INVENTORY.md` |
| 构建/刷写 | `docs/BUILD-GUIDE.md` |

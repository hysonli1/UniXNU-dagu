# AGENTS.md — UniXNU × dagu：AI 助手/开发者入口

> 这是**入口**，不是手册。细则按需读：[`work-rules.md`](work-rules.md)（怎么干活）、
> [`_work/knowledge/repo-placement.md`](_work/knowledge/repo-placement.md)（落点/禁止/提交）、
> [`_work/knowledge/project-mechanics.md`](_work/knowledge/project-mechanics.md)（三棵树、同名覆盖、补丁分层、验证最小集）、
> [`_work/index.md`](_work/index.md)（现在做到哪）。2026-11-30 起为单机工作区（旧「Mac VM + Windows」流程已作废）。

## 0. 四条铁律

1. **`UniXNU/` 零修改**：不在官方仓库产生任何未提交改动。需要改官方代码 = 走上游 PR，不落工作区。
2. **设备专属改动只进本仓**；UEFI/固件板级改动进 `../uefi-dagu/`。设备专属文件**禁止**出现在 `UniXNU/`。
3. **能机制覆盖就不改源**：同名覆盖 / `os_overrides` / `feeds.toml` / 板级补丁，优先于动官方文件。
4. **未经用户明确允许，禁止 push**（含 `--force`、推 tag、建 PR、触发远端发布）。本地 commit 可以；获准只对当次推送有效。

## 1. 仓库职责（一句话版）

| 路径 | 职责 | 能改 |
|---|---|---|
| `UniXNU/` | 官方框架：构建系统、组件目录、OS profile、通用 UEFI 包 | ❌ |
| `UniXNU-dagu/`（本仓） | 设备仓：板级配置/补丁/脚本/`package/`/`_work/`（唯一知识入口） | ✅ 主修改区 |
| `../uefi-dagu/` | Mu-Silicium 固件：`Platforms/Xiaomi/daguPkg/`、BootShim、DTB | ✅ |
| `../inputs/`、`../refs/` | IPSW/工具链；参考实现 | ⚠️ 只读 |

落点明细见 `repo-placement.md` §1–§3。

## 2. 开工顺序（不要跳）

1. `_work/index.md` → 焦点与路由；
2. 目标模块现行文档：`package/drivers/{Adreno650,Video}/{PLAN,ARCHITECTURE}.md`、`package/drivers/UfsDisk/ARCHITECTURE.md` 或 `_work/modules/<模块>/`；
3. 本文件 §0 四条铁律；4. 要动的文件 + 相邻代码。

## 3. 落点速查（详解在 repo-placement.md）

| 改什么 | 放哪 |
|---|---|
| 板级开关/组件/archives/ADT/存储几何/内核参数 | `board.toml`、`configs/dagu_defconfig` |
| 设备树（**只放内存节点**） | `dts/dagu.dts` |
| XNU 板级补丁 | `patches/xnu/*.patch`（USB 控制台在 `patches/xnu/usb-console/`）+ `patches/xnu/series` 登记 |
| 显示补丁 / Metal 前端 / 转换器补丁 | `patches/dagu-display-*.patch`（`scripts/dagu/dagu-gop-display.py` 打组件副本）、`patches/dagu-gpu-metal-*.patch`（`scripts/dagu/userland/dagu-gpu-metal-{plugin,bridge}-variant.py` 打 staging 副本） |
| 核心底座 / 板级编排 / SysHook（`package/core/`） | `package/core/Common/`（`libCommon.a`：`types.h`、`mmio/`、`debug/`+`DaguCmdRegistry`、`hwmonitor/` v3、`bootlog/`、`fs/`、`init/DaguInitTable`）、`package/core/Board/`（`libBoard.a`：5 张硬件真源表 + `DaguBoardInit` L0–L6 含 `dagu_board_init_run_bsd()` + `DaguBoardCmds`）、`package/core/SysHook/`（`libSysHook.a` + `hooks/<os-profile>/*.toml` 声明式挂载编排） |
| SM8250 SoC 单一主权层（`package/soc/`） | `package/soc/Qcom/`（`libQcom.a`：`rpmh/`、`spmi/`、`clk/`、`pinctrl/`、`geni/`、`scm/`、`ipc/`、`smmu/`） |
| 功能与外设驱动（`package/drivers/`，15 目录 = 15 `.a`） | `package/drivers/{Adreno650,Audio(kernel/+userland/),Backlight,Bluetooth,Buttons,Display,KeyStore,Performance(epss/),Power(platform/battery/charging/rtc),Sensors(qcom/dagu/simulated/hub),Touch,UfsDisk(libUfsDisk.a),Usb(libUsb.a),Video(core/hfi/codec/services),Wifi}/`（旧三容器 `NativeUfs` 已归档至 `package/_NO_USE/`；板级 UEFI `DaguLogDxe` 在 `../uefi-dagu/Platforms/Xiaomi/daguPkg/`） |
| 构建、编排与门禁脚本 | `scripts/`（`build-arm-driver.py`、`check-device.sh`）、`scripts/dagu/`（`dagu.mk`/`module.mk`/`dagu-cc.py`/`dagu-make.py`/`macho_gate.py` + 19 个 `package/{core,soc,drivers}/*/build.mk`、4 个特异内核脚本、`build-single-apfs-image.py`、`compose-hooks.py`、`check-modules.py`）、`scripts/dagu/userland/`（7 个手工用户态/GPU 脚本），及 `patches/scripts/` |
| 构建封装 / 取证 / 双系统 / 监控 / Web 诊断工具 | `_work/tools/{build,forensics,dual_sys,monitor,web-diag}/`（见 `_work/tools/README.md`） |
| 固件平台代码 / 知识状态决策 | `../uefi-dagu/Platforms/Xiaomi/daguPkg/`；`_work/`（独立 git：`knowledge/`、`modules/`、`decisions.md`、`tools/`） |

### 3.1 编码与日志硬规（新模块强制，2026-12-07 起）

- **类型**：一律 `#include "types.h"`（`package/core/Common/`），用 `UINT*/INT*/UINTN/BOOL/VOID/CHAR8/ADDRESS` 等标准类型，**不手写裸 `uint*_t`/`int*_t`/`size_t`**（仅 IOKit 虚函数覆盖与 `extern "C"` XNU 签名可例外，须就近注释）。
- **日志**：新模块必须链接 `package/core/Common/debug`（v2）——先到 `DebugTags.def` 注册 `MODULE_TAG`/`MODULE_SUB`（去 `SUB_` 前缀），入口 `SetMasks` + `ApplyBootArgs`，打印只用 `LOG_VERBOSE/DEBUG/INFO/WARN/ERROR/ALWAYS(TAG, SUB, …)`，**禁止裸 `kprintf` 与旧版 `LOG_S_*`**，并遵守 `INFO` 极简/`DEBUG` 细节/`VERBOSE` 高频的瘦身分级。细则：`_work/knowledge/bringup-playbook.md` §3、阶段门禁 `_work/knowledge/dagu-roadmap.md` §5、决策 `_work/decisions.md` D-019。
- **SoC 单主权、观测、SysHook 与构建红线**：共享硬件必须走 `package/soc/Qcom/` 单一权威实现（RPMh 2 槽 Active TCS、SPMI 共享锁、GCC `0x52008` 唯一写者 `QcomClk`、TLMM RMW `QcomTlmm`、GENI `QcomGeni*`、SCM/MDT/PAS `QcomScm`/`QcomPas`、IPC `QcomSmem/Smp2p/Glink/Qmp`、Apps SMMU `0x15000000` 唯一写者 `QcomAppsSmmu`），禁止外设自建私有映射；状态观测与跨模块数据统一走 `package/core/Common/hwmonitor/`（`HWMonitor` v3 驱动自治 + 值槽 SeqLock，禁跨包 `weak_import` 偷读）；用户态覆盖与沙箱白名单统一走 `package/core/SysHook/` + `scripts/dagu/compose-hooks.py`；内核模块严格「1 个模块目录 = 1 个 `.a`」经 `package/{core,soc,drivers}/<Mod>/build.mk` 接入 `scripts/dagu/dagu.mk`（`scripts/dagu/macho_gate.py` 门禁）；早启钩子统一进 `DaguBoardInit` 不新增 XNU 补丁；提交前跑 `bash scripts/check-device.sh` 全绿。

## 4. 提交规范

- 前缀 `feat(<area>)` / `fix(<area>)` / `build(<area>)` / `docs` / `chore`；`<area>` 用实际模块名（`ufs` `display` `a650` `payload` `scripts`…）。**一个提交一件事**，通用修复与板级改动不许混提。
- 提交前：`git -C ../UniXNU status` 为空；`git status` 只含本次文件；`git diff --cached --stat` 无意外大件；专有二进制不入库。`_work/` 独立仓库，状态变化单独提交。
- **调试期**：允许在一个基线提交上反复 `git commit --amend` 迭代，用 `git reflog` 做回滚追踪；验证通过后再拆分/整理成干净提交。
- **`git add` 一律按显式文件路径**，禁止 `git add -A` / `git add .`。
- **子 agent 分工**：lead 负责拆解、决策与审阅；重实现、审计、构建下发给子 agent，并复用已有 builder。

## 5. 验证（最小集，按改动类型挑）

1. 产物 sha256 与改前比对（bit-identical 最强；payload 含随机种子不强求）。
2. 脚本移动/同名覆盖 → 查 `tree/scripts` 遮蔽清单，换块板跑 `unixnu tree` 做外溢回归。
3. 补丁改动 → 按 `arch→soc→os→device` 顺序 `git apply --check` 全过。
4. 改 `board.toml` 的 ADT/内核参数 → **必须**重建 payload + bootimg；改 defconfig → **必须**重跑 `defconfig-dagu.sh` 再构建。
5. 纯文档 → 引用检查 + Markdown 结构，并在汇报里注明跳过构建。

完整清单见 `_work/knowledge/project-mechanics.md` §验证最小集。

## 6. 绝对禁止

- 改 `UniXNU/` 任何文件（含「顺手小修」）；把设备专属文件放进 `UniXNU/`。
- 未经许可 push / 建 PR / 触发远端发布。
- 提交 IPSW、kernelcache、磁盘镜像、trust cache、Data seed、厂商固件（清单进 `proprietary-files.txt`）。
- 手改 `out/` 或 `tree/` 让构建「过」；在 `inputs/` 内增删改。
- 改动受 SHA-256 钉死的 ABI 头文件（如 `package/drivers/Bluetooth/userland/qbt_ios17_layout.h`）。

## 7. `_work/` 目录树（封闭白名单）

```text
_work/                         # 独立 git 仓；顶层封闭白名单，禁建其他顶层目录
├── index.md                   # 全局焦点与路由（不写长正文）
├── decisions.md               # 重大方向决策（只追加）
├── assets.md                  # 仓库/资产/产物清单
├── knowledge/                 # 跨模块通用知识
├── tools/                     # 跨模块通用工具（build / forensics / dual_sys / monitor / web-diag）
├── third-party/               # 第三方只读参考
├── tmp/                       # 跨模块未知/临时产出兜底（阶段结束清空）
└── modules/<模块>/            # 按模块归口（代码仓已有 PLAN/ARCHITECTURE 时不重复建）
    ├── scripts/               # 本模块可复用测试/分析脚本
    └── tmp/                   # 本模块草稿 patch / 一次性排查报告（阶段结束清空）
```

> 按需创建，严禁超出此树自创顶层目录；未知产出先落 `tmp/`，需长期转正须用户确认（细则见 `work-rules.md` §7）。

## 8. 索引

| 想知道 | 去哪 |
|---|---|
| 现状/下一步/决策 | `_work/index.md`、`_work/decisions.md` |
| 全机点亮路线图 / 新模块移植规范与硬门禁 | `_work/knowledge/dagu-roadmap.md`、`_work/knowledge/bringup-playbook.md` |
| 开工/收工/证据/`_work/` 目录规则 | `work-rules.md` |
| 脚本目录 / 构建机制 / 补丁目录 | `_work/knowledge/scripts-catalog.md`、`_work/knowledge/project-mechanics.md`、`patches/README.md` |
| 硬件事实 / GPU 硬件取证 | `_work/knowledge/hardware.md`、`_work/modules/gpu/` |
| 工具（构建/取证/双系统/监控/Web 诊断） | `_work/tools/README.md` |
| 历史 | 不保留独立归档；需要时查设备仓 / `_work` 仓 git 历史 |

# AGENTS.md — UniXNU × dagu：AI 助手/开发者入口

> 这是**入口**，不是手册。规则拆成了三处，按需读：
> - **怎么干活**（开工/收工/证据/记录）→ [`work-rules.md`](work-rules.md)
> - **放哪、什么不能改、提交规范** → [`_work/knowledge/repo-placement.md`](_work/knowledge/repo-placement.md)
> - **构建机制与陷阱**（三棵树、同名覆盖、补丁分层、验证最小集）→ [`_work/knowledge/project-mechanics.md`](_work/knowledge/project-mechanics.md)
> - **现在做到哪** → [`_work/index.md`](_work/index.md)
>
> 本文件只保留**每次都要遵守的铁律**与索引。2026-11-30 起为单机工作区（旧「Mac VM + Windows」流程已作废）。

## 0. 四条铁律

1. **`UniXNU/` 零修改**：不在官方仓库产生任何未提交改动。需要改官方代码 = 走上游 PR，不落工作区。
2. **设备专属改动只进本仓**；UEFI/固件板级改动进 `../uefi-dagu/`。设备专属文件**禁止**出现在 `UniXNU/`（历史事故：14 个文件误入，见 `_work/archive/MIGRATION.md`）。
3. **能机制覆盖就不改源**：同名覆盖 / `os_overrides` / `feeds.toml` / 板级补丁，优先于动官方文件。
4. **未经用户明确允许，禁止 push**（含 `--force`、推 tag、建 PR、触发远端发布）。本地 commit 可以；获准只对当次推送有效。

## 1. 仓库职责（一句话版）

| 路径 | 职责 | 能改 |
|---|---|---|
| `UniXNU/` | 官方框架：构建系统、组件目录、OS profile、通用 UEFI 包 | ❌ |
| `UniXNU-dagu/`（本仓） | 设备仓：板级配置/补丁/脚本/`package/`/`_work/`（唯一知识入口） | ✅ 主修改区 |
| `../uefi-dagu/` | Mu-Silicium 固件：`Platforms/Xiaomi/daguPkg/`、BootShim、DTB | ✅ |
| `../inputs/`、`../refs/` | IPSW/工具链；参考实现 | ⚠️ 只读（`inputs/` 本机尚不存在） |

落点明细（含当前真实目录、同名覆盖清单）见 `_work/knowledge/repo-placement.md` §1–§3。

## 2. 开工顺序（不要跳）

1. `_work/index.md` → 焦点；2. 目标模块 `_work/modules/<x>/status.md` → 断点；3. 本文件 §0 铁律；4. 要动的文件 + 相邻代码。
5. 判断改动类型 → 查 `repo-placement.md` 的落点表；涉及构建机制 → 查 `project-mechanics.md`。

## 3. 落点速查（详解在 repo-placement.md）

| 改什么 | 放哪 |
|---|---|
| 板级开关/组件/archives/ADT/存储几何/内核参数 | `board.toml`、`configs/dagu_defconfig` |
| 设备树（**只放内存节点**） | `dts/dagu.dts` |
| XNU 板级补丁 | `patches/xnu/*.patch` + `patches/xnu/series` 登记 |
| 显示组件补丁 | `patches/dagu-display-*.patch`（由 `build-gop-display-dagu.py` 应用） |
| UFS 驱动（vendored，可直接改） | `package/NativeUfs-dagu/`（来源 `UniXNU/ShengUfs@dc3a1d6`） |
| GPU(A650) / 显示 glue / 板级 UEFI / 日志 | `package/A650/`、`package/DaguDisplayGlue.cpp`、`package/DaguPkg/`、`package/BootLog.cpp` |
| 构建脚本（9 个，与代码结构绑定） | `scripts/`（被 board.toml/configs 引用，随代码提交） |
| 构建封装 / 取证 / 双系统工具 | `_work/tools/{build,forensics,dual_sys}/`（见 `_work/tools/README.md`） |
| 固件平台代码 | `../uefi-dagu/Platforms/Xiaomi/daguPkg/` |
| 知识 / 状态 / 决策 | `_work/`（独立 git）：`knowledge/` 现行知识、`modules/` 状态、`decisions.md`、`archive/`（历史只读） |

## 4. 提交规范

- 前缀：`feat(<area>)` / `fix(<area>)` / `build(<area>)` / `docs` / `chore`；`<area>` 用实际模块名（`ufs` `display` `a650` `payload` `scripts` `docs`…）。
- **一个提交一件事**；通用修复与板级改动不许混提。
- 提交前：`git -C ../UniXNU status` 为空；`git status` 只含本次文件；`git diff --cached --stat` 无意外大件；专有二进制不入库。
- `_work/` 是独立仓库：状态变化单独在 `_work` 里提交，不进本仓。

## 5. 验证（最小集，按改动类型挑）

1. 产物 sha256 与改前比对（bit-identical 最强；payload 含随机种子不强求）。
2. 脚本移动/同名覆盖 → 查 `tree/scripts` 遮蔽清单，换块板跑 `unixnu tree` 做外溢回归。
3. 补丁改动 → 按 `arch→soc→os→device` 顺序 `git apply --check` 全过。
4. 改 `board.toml` 的 ADT/内核参数 → **必须**重建 payload + bootimg。
5. 改 defconfig → **必须**重跑 `unixnu defconfig` 再构建。
6. 纯文档 → 引用检查（不指向已删除/已归档文件）+ Markdown 结构即可，并在汇报里注明跳过构建。

完整清单见 `_work/knowledge/project-mechanics.md` §验证最小集。

## 6. 绝对禁止

- 改 `UniXNU/` 任何文件（含「顺手小修」）。
- 未经许可 push / 建 PR / 触发远端发布。
- 设备专属文件放入 `UniXNU/`。
- 提交 IPSW、kernelcache、磁盘镜像、trust cache、Data seed、厂商固件（清单进 `proprietary-files.txt`）。
- 手改 `out/` 或 `tree/` 让构建「过」。
- 在 `inputs/` 内增删改；动 `board-bak*.toml`（用户备份，暂不动）。
- 让 `_work/archive/` 里的历史文档继续"生长"（只查证，不更新）。

## 7. 索引

| 想知道 | 去哪 |
|---|---|
| 现状/下一步/决策 | `_work/index.md`、`_work/decisions.md` |
| 怎么开工/收工/留证据 | `work-rules.md` |
| 项目入门/构建/流程 | `_work/knowledge/build-pipeline.md`、`_work/knowledge/project-mechanics.md` |
| 硬件事实 / 存储细节 | `_work/knowledge/hardware.md`、`_work/knowledge/ufs-facts.md` |
| 显示 / GPU 证据 / 路线 | `_work/modules/display/`、`_work/archive/gpu-re/00-STATUS.md`、`_work/archive/PLAN-BASE-DRIVERS.md` |
| 历史过程 | `_work/archive/`（含旧 AGENTS 双主机口径、迁移记录、里程碑） |

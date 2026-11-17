# AGENTS.md — UniXNU × dagu 代码修改规范

> 适用范围：`/Users/mymac/Desktop/work/unixnu-dagu-3/`（**Mac，权威代码工作区**）下所有仓库；Windows 侧同名工作区只是**设备操作 + 中转/参考区**（见 §1.3）。
> 面向 AI 助手与开发者：**动手改代码前先读完本文档**。违反「零修改原则」的改动一律回滚重做。
> 背景教训：曾有 14 个设备专属文件被误改/误加进官方仓库 `UniXNU/`，后经专项迁移才搬回 `UniXNU-dagu/`。本文档的目标是让这类事故不再发生。

---

## 0. 四条铁律（TL;DR）

1. **官方仓库 `UniXNU/` 零修改**——任何情况下不在 `UniXNU/` 里产生未提交改动。需要改官方代码 = 走上游 PR 流程，不落工作区。
2. **设备专属的一切都放 `UniXNU-dagu/`（UEFI 板级放 `uefi-dagu/`）**——脚本、补丁、配置、设备树、板级 UEFI 包。
3. **能用机制覆盖就不改源**——共享脚本用「同名覆盖」，OS profile 差异用 `os_overrides`，组件版本差异用 `feeds.toml` 覆盖，均不触碰官方文件。
4. **未经用户允许，禁止 push**——`git push`、`git push --force`、推送 tag、推送任何分支到任何远端，一律必须先获得用户明确许可。本地 commit 可以做，推送必须问。

---

## 1. 目录职责（哪些能改，哪些不能）

| 目录 | 職責 | 能否修改 | 说明 |
|---|---|---|---|
| `UniXNU/` | 官方框架仓库（`git@github.com:UniXNU/UniXNU.git`）：构建系统 `scripts/unixnu/`、共享构建脚本、组件目录 `components.toml`、OS profile `profiles/`、通用 UEFI 包 `package/UniXNUPkg/`、平台补丁 `patches/` | ❌ **不能** | **零修改原则**。本地 checkout 保持与 `origin/main` 一致；`git -C UniXNU status` 必须干净 |
| `UniXNU-dagu/` | 私有设备仓库（dagu 专属）：`board.toml`、defconfig、DTS、板级补丁、设备脚本、`DaguPkg`、文档、`feeds.toml`、`unixnu.lock` | ✅ **能** | **主要修改区域**。设备专属改动的第一落点 |
| `uefi-dagu/` | UEFI 固件仓库（Mu-Silicium）：`Platforms/Xiaomi/daguPkg/`、`Silicium-ACPI` 板级部分、固件资源（DTB 等） | ✅ **能** | UEFI/固件相关修改；dagu 专属固件代码放这里 |
| `inputs/` | 输入文件：IPSW、原厂 FDT、交叉工具链等 | ⚠️ **谨慎** | **只读引用**。不修改、不移动、不删除；脚本中用绝对/配置路径引用。任何提取产物放 `out/` 或 `.cache/`，不回写 `inputs/` |
| `refs/` | 参考实现（只读学习用） | ❌ 不改 | 参照资料，不是修改目标 |
| `UniXNU-dagu/out/`、`dagu-measured/` | 构建产物（`unixnu build` 输出到**设备仓库**的 `out/`）与 Windows 侧历史镜像 | — | 不入库、不手改；陈旧时整体删除重建（见 §4.4） |

### 1.1 `UniXNU-dagu/` 内部落点速查

| 要改的东西 | 落点 |
|---|---|
| 板级编译开关 | `UniXNU-dagu/configs/dagu_defconfig` |
| 组件选择、内核 archives、ADT、存储几何、内核参数 | `UniXNU-dagu/board.toml` |
| 板级内核补丁 | `UniXNU-dagu/patches/xnu/`（并登记进 `patches/xnu/series`） |
| 驱动板级改动 | `UniXNU-dagu/patches/`（如 `shengufs-dagu.patch`，构建时自动应用） |
| 板级/设备专属构建脚本 | `UniXNU-dagu/scripts/`（含子目录，如 `scripts/dual_sys/`） |
| 板级 UEFI 包 | `UniXNU-dagu/package/DaguPkg/`（映射到 `tree/kits/dagu`） |
| 组件版本锁定差异 | `UniXNU-dagu/feeds.toml`（`[[source]]` 覆盖）+ `unixnu.lock` |
| 设备树 | `UniXNU-dagu/dts/dagu.dts` |
| 文档/移植记录 | `UniXNU-dagu/docs/`、`porting.toml` |

### 1.2 dagu 专属文件清单（规范化迁移后的实际落点）

> 2026-11 完成「规范化迁移」：设备专属文件全部从官方仓库搬到设备仓库。**在 `UniXNU/` 里搜不到它们是正常的**，别以为丢了，也别再往官方仓库里加。

| 文件/目录（`UniXNU-dagu/` 下） | 用途 |
|---|---|
| `board.toml` | 板级配置（组件、archives、ADT、存储几何、`os_overrides`） |
| `configs/dagu_defconfig` | 内核编译开关 |
| `dts/dagu.dts` | 板级设备树（只放内存节点；UFS 节点一加启动就冻死） |
| `drivers/ShengUfs/` | UFS 驱动（git 子模块，不要直接改） |
| `patches/xnu/` + `series` | XNU 补丁与顺序（含 `dagu-bootlog-panic-flush.patch`、`dagu-kprintf-release.patch`、`dagu-video-physical.patch`） |
| `patches/shengufs-dagu.patch` | UFS 驱动板级改动（构建时自动应用） |
| `package/DaguPkg/` | 板级 UEFI 驱动（DaguLogDxe 等） |
| `package/BootLog.cpp` | 持久化日志写入器（UFS 日志窗 + panic flush） |
| `package/native_source_storage_parent.cpp` | 存储父类注册（`boot_progress_poll` weak no-op） |
| `scripts/dual_sys/` | 双系统分区工具（`gpt.py`、`partition.py`、`restore.sh`、`write_gpt.sh`、`f2fs-shrink.c`…） |
| `scripts/build-sheng-ufs-dagu.py` | UFS 驱动构建（prepend iOS `TargetConditionals.h`，190 槽 ABI） |
| `scripts/build-sheng-platform-power-dagu.py` | PMGR shim |
| `scripts/build-owner-systemos-policy.py` | SystemOS 签名策略 |
| `scripts/audit-storage-interface.py`、`patch-xnu-entry-probe.py`、`parse_fdt.py`、`prepare-dagu-firmware.py`、`build-all.sh`、`package.sh` | 存储 ABI 审计、入口探针、FDT 解析、固件准备、一键编译、打包 |
| `scripts/build-arm-driver.py` | 共享驱动构建（**同名覆盖**官方版，见下） |
| `feeds.toml` + `unixnu.lock` | 组件版本覆盖与解析锁定 |
| `docs/` | 项目文档（含 `abi-scripts/`、`bootlog-tools/`） |

**同名覆盖清单**（设备同名文件静默覆盖官方文件，必须在此登记）：

| 文件 | 覆盖原因 | 上游对应 | 分叉日期 |
|---|---|---|---|
| `scripts/build-arm-driver.py` | 加 iOS `TargetConditionals`（190 槽 ABI） | `UniXNU/scripts/build-arm-driver.py` | 2026-11-16 |

### 1.3 双主机布局（Mac 权威 / Windows 中转）

| 主机 | 角色 | 仓库位置 |
|---|---|---|
| **Mac**（`ssh mymac@192.168.8.34`，`/Users/mymac/Desktop/work/unixnu-dagu-3`） | **唯一权威代码工作区** + 编译主机（macOS 14.5 x86_64 VM） | `UniXNU/`、`UniXNU-dagu/`、`uefi-dagu/`、`inputs/`、`refs/` 都是真实 git 仓库；构建产物在 `UniXNU-dagu/out/` |
| **Windows**（`D:\Users\12189\Desktop\work\deepseek\work-place\work\uinxnu-dagu-3`） | 设备操作（adb/fastboot）+ **中转、参考区** | `mirror/{UniXNU,UniXNU-dagu,refs}` 是**无 `.git` 的静态快照，只读**；另有 `bootlog/`、`dagu-measured/images/`、`tools/twrp/`、`shared-folder/` |

- 本文所有相对路径默认按 **Mac** 布局理解；在 Windows 上把 `UniXNU/`、`UniXNU-dagu/` 读作 `mirror/UniXNU/`、`mirror/UniXNU-dagu/`。
- **禁止在 Windows 侧改代码或 commit**：`mirror/` 不是仓库（`git status` 直接报 `not a git repository`），改动回不到 Mac。改代码、跑构建、`git commit` 一律在 Mac。
- 文档（本文件、`UniXNU-dagu/docs/PROJECT-GUIDE.md` 等必要文档）两侧各存一份、内容一致、**统一 LF**；Mac 侧为权威，改完 `scp` 一份到 Windows 根目录。

---

## 2. 修改规则

### 2.1 什么情况改 `UniXNU-dagu/`

**默认答案：所有 dagu 专属改动。** 判定标准：这段代码/配置换个板子就不再成立 → 设备专属 → `UniXNU-dagu/`。

- 新增构建脚本（如 `build-sheng-ufs-dagu.py`、`build-sheng-platform-power-dagu.py`）→ `UniXNU-dagu/scripts/`
- 手工工具（如 `dual_sys/restore.sh`、`restore_gpt.py`、`write_gpt.sh`）→ `UniXNU-dagu/scripts/dual_sys/`
- 板级内核补丁 → `UniXNU-dagu/patches/xnu/`，并在设备 `series` 中按依赖顺序登记
- defconfig、board.toml、DTS、ADT 默认值、分区几何 → 对应设备仓库文件
- 板级 UEFI 驱动（DaguLogDxe 等）→ `UniXNU-dagu/package/DaguPkg/`

**机制事实**（迁移方案 §1，源码证据见文末）：设备仓库的 `scripts/` 是编译系统一等公民。构建树组装时按「官方 → SoC → 设备」顺序递归复制进 `tree/scripts/`，`board.toml [kernel] archives` 的裸文件名解析到 `tree/scripts/<name>`，因此脚本搬进 `UniXNU-dagu/scripts/` 后 **`archives` 条目零改动即可命中**。注意 `archives` 只认「裸文件名 → `tree/scripts/`」或绝对路径，**不支持 `device:` 前缀**；`component:ID` 条目走官方 `components.toml` 的构建 recipe。

### 2.2 什么情况改 `uefi-dagu/`

- dagu 固件平台代码：`uefi-dagu/Platforms/Xiaomi/daguPkg/`（dsc/fdf、板级驱动）
- 固件输入准备脚本仍放 `UniXNU-dagu/scripts/`（如 `prepare-dagu-firmware.py`，由 `board.toml [firmware] preflight` 引用）
- **通用 UEFI 代码（`UniXNUPkg/`：AdvancedLogDxe、UniXNULib/Menu.c、Ui.c 等）的修复优先上游化**，不在 `uefi-dagu/` 里维护私有副本；确需私有时按迁移方案 Q3 六步清单整包迁移，并处理 `unixnu build package` 步骤兼容（该步骤默认在 STEPS 里，找不到 `UniXNUPkg` 会整体失败）。

### 2.3 什么情况用「同名覆盖」

**场景**：共享脚本（官方 `UniXNU/scripts/` 里的文件）需要为 dagu 做定制，且无法参数化/上游化时。

**做法**：把定制版本放 `UniXNU-dagu/scripts/` **同名同相对路径**。构建树组装时设备副本最后复制，**静默覆盖**官方版本。

**代价（采用前必须确认接受）**：
- 覆盖是**静默**的，无任何告警；
- 只影响本板，收不到上游对该脚本的后续修复，会逐渐脱节；
- 全局基础设施脚本（如 `build-arm-driver.py`，被 `components.toml` 10 个组件 recipe 引用）**禁止遮蔽**——通用修复一律上游化。

**同名覆盖 + 验证清单**：
- [ ] 文件名/相对路径与官方**完全同名**才生效；
- [ ] 覆盖后执行 `find out/dagu/*/tree/scripts -type f` 与两仓库 `scripts/` 对照，确认**只有预期文件**被遮蔽；
- [ ] 在注释开头写明「同名覆盖原因 + 上游对应文件 + 分叉日期」；
- [ ] 每次同步上游后复查该文件 diff，评估能否收敛回上游。

**⚠️ 现存例外（已知技术债，不能当先例）**：`UniXNU-dagu/scripts/build-arm-driver.py` 目前**就是**官方同名脚本的覆盖版（2026-11-16 分叉，加 iOS `TargetConditionals` 以拿到 190 槽 ABI）。这与 §2.7「禁止遮蔽全局基础设施脚本」冲突，但当时无法在不动 `UniXNU/` 的前提下解决。**收敛路径**：把 `TARGET_OS_OSX` 处理做成官方脚本可接受的参数/配置项 → 提上游 PR → 合并后删除该覆盖。在那之前，任何**新的**全局脚本遮蔽都必须先问用户。

### 2.4 什么情况用 `os_overrides`

**场景**：同一块板要跑多个 OS profile，且某个 profile 下 board.toml 的部分值不同（例如换 OS 分支后 `config_fragments`、`payload.root_policies` 不同），或 OS profile 自带的值（如 OS 层 `patch_series`）需要为本板改写。

**做法**：只改设备仓库 `board.toml`，不动官方 `profiles/`：

```toml
# [os_overrides."<os-profile-name>"] 的表合并到板级值之上；其他表丢弃。
# remove 列出合并后要删除的点分键。
[os_overrides."ipados-26.5.2-23F84".kernel]
config_fragments = ["arch:configs/common.config", "os:configs/ipados.config"]

[os_overrides."ipados-26.5.2-23F84"]
remove = ["payload.root_policies"]
```

机制：所选 profile 的 overrides 表合并到板级值上，`remove` 数组在合并后按点分键删除（如 `payload.runtime.appsync`）；`remove = ["kernel.patch_series"]` 后再完整重列即可完全接管补丁序列。

**优先级**：能留上游的事实修正（如补丁依赖顺序错误）→ 上游修 + PR 说明；仅本板成立的差异 → `os_overrides`。

### 2.5 组件版本差异用 `feeds.toml`（不改 `components.toml`）

- 官方 `UniXNU/components.toml` 是**全局**组件目录（`revision` 是全局 pin），**不为单板改**。
- 仅 dagu 需要的版本：在 `UniXNU-dagu/feeds.toml` 增加同 `(kind, name)` 的 `[[source]]`（含 `git` + `commit`）——设备层最后读、同键覆盖；`unixnu.lock`（位于设备仓库）记录解析 commit。
- 已是子模块的组件（如 `UniXNU-dagu/drivers/ShengUfs`）由子模块 commit 天然锁定。

### 2.6 补丁序列（`patch_series`）

- 分层顺序拼接：`arch:` → `soc:` → `os:` → `device:`，逐条 `git apply` 到 XNU 源码，**不是二选一**。
- series 行：带 `arch:/soc:/os:/device:`/`component:` 前缀的走统一解析，否则相对 series 自身目录。
- **同一 patch 出现在两层会硬报错**（"patch appears twice"）。
- 板级补丁只进 `UniXNU-dagu/patches/xnu/series`（device 层）；跨层顺序依赖（如 `zzz-boot-progress` 必须晚于 `sheng-platform-power` 应用）导致 device 层不够用时，用 `os_overrides` 重写序列，**不改官方 OS series**。

### 2.7 ⛔ 绝对禁止

- **禁止修改 `UniXNU/` 任何文件**（含 `scripts/`、`components.toml`、`profiles/`、`package/`、`patches/`、文档），包括「顺手的小修」。通用修复 = 提 PR 到上游，合并后 `git pull`。
- **未经用户明确允许，禁止 `git push`**——包括普通 push、`--force`、`--follow-tags`、推送 tag、推送任何分支到任何远端（含 `origin`、fork、upstream）。同样禁止以任何方式让本地提交进入远端（如通过 CI 触发发布、`gh pr create` 建 PR 也算远端可见动作，须先获准）。commit 可以做，push 必须先问、得到明确同意才执行。
- 禁止把设备专属文件放进 `UniXNU/`（哪怕只是临时放）。
- 禁止用同名覆盖遮蔽全局基础设施脚本（`build-arm-driver.py` 等被多组件 recipe 引用的文件）。
- 禁止提交 Apple IPSW、kernelcache、磁盘镜像、trust cache、Data seed、厂商固件等专有二进制（输入列在 `proprietary-files.txt`，实体留在 `.cache/firmware`）。
- 禁止手改 `out/` 下的产物或 `tree/` 暂存树来「让构建过」——回到源头改 `UniXNU-dagu/`。
- 禁止在 `inputs/` 内增删改文件。

### 2.8 修改落点决策流

```
要改的代码/配置是哪类？
├─ dagu 专属（换个板就不成立）
│   ├─ 内核补丁 / 脚本 / 配置 / DTS / 板级 UEFI 包 → UniXNU-dagu/（§2.1）
│   └─ 固件平台代码 / 固件资源            → uefi-dagu/（§2.2）
├─ 共享代码，需要为本板定制
│   ├─ 能参数化或属通用缺陷修复           → 上游 PR（UniXNU/ 零修改；建 PR 前须用户允许）
│   ├─ 不能参数化、必须私有定制           → 同名覆盖 UniXNU-dagu/scripts/（§2.3）
│   └─ 仅某 OS profile 下不同             → os_overrides（§2.4）
├─ 组件版本差异                          → UniXNU-dagu/feeds.toml（§2.5）
└─ 官方 OS profile 的值要为本板改写       → os_overrides（§2.4）
```

---

## 3. 提交规范

### 3.1 Commit message 格式

沿用上游 CONTRIBUTING 的前缀约定，**一个提交只做一件事**：

| 前缀 | 用途 | 示例 |
|---|---|---|
| `feat(<area>)` | 新能力 | `feat(ufs): bind IOBlockStorageDevice symbols for unsigned root` |
| `fix(<area>)` | 缺陷修复 | `fix(payload): probe cave base for Xcode 15 kernels` |
| `docs` | 文档 | `docs: record UFS partition geometry in CONFIGURATION.md` |
| `build(<area>)` | 构建系统/脚本 | `build(scripts): move build-sheng-ufs-dagu.py to device repository` |
| `chore` | 维护 | `chore: refresh unixnu.lock` |

`<area>` 用模块名：`kernel` `ufs` `payload` `firmware` `adt` `scripts` `docs` 等。

**硬性要求**：
- **通用改动与板级改动严禁混在一个提交**（历史混合提交 `4a19d8d` 是反面教材：entry-probe 通用修复与 dagu 板级改动混提，事后拆分成本高）。
- 每个提交信息「描述改动」，文档「描述现状」；subject 一行说清，必要时正文写动机与影响面。
- 提交前自检：`git -C UniXNU status` 干净（零修改原则）；`git -C UniXNU-dagu status` 只含本次相关文件。
- 专有二进制不入库（见 §2.7）。

### 3.2 Git 推送纪律（push 禁令）

- **默认状态：只在本地 commit，不推送。** 任何 `git push`（含 `--force`、推 tag、推分支到任何远端）**必须先征得用户明确允许**，并在获准后才执行；获准只对当次明确描述的推送生效，不构成后续推送的永久授权。
- 同理，创建 PR / 发起远端可见动作（`gh pr create`、触发发布 workflow 等）也算远端动作，须先获准。
- 需要推送时，向用户报告：推哪个仓库、哪个分支、哪些 commit（`git log origin/<branch>..<branch>`），等用户明确同意后再推。
- 推送被拒或用户未回复 = 不推，保持本地状态并在汇报中说明「已 commit，未 push，等待许可」。
- `git pull`/`git fetch`（拉取）不受限，但合并上游前照常遵守零修改原则与验证要求。

### 3.3 每次修改需要验证什么

**通用验证**（按改动类型裁剪）：

1. **基线对比**：改前记录产物 SHA-256（`kernel.macho`、`SILICIUM_UEFI.fd`、`out/.../boot/*.img`），改后重建比对；**bit-identical 是最强证据**，有意变更则 diff 范围与改动一致。
2. **构建树组装**（涉及脚本移动/同名覆盖时）：
   `unixnu tree -D ../UniXNU-dagu` → 检查 `UniXNU-dagu/out/dagu/<os>/<config>/tree/`：
   - 设备脚本就位且**内容与设备仓库一致**；
   - `package` → `UniXNU/package`、`kits/dagu` → `UniXNU-dagu/package` 均为符号链接；
   - `find tree/scripts -type f` **无意外同名文件**。
3. **内核**：`unixnu build kernel` → `logs/archive-NN-*.log` 逐个核对（尤其改过的 archive/component）。
4. **补丁序列**：按 `arch→soc→os→device` 顺序 `git apply --check` 全部补丁；或构建日志零失败、无 "patch appears twice"。
5. **固件**：`unixnu build firmware` → `logs/firmware-preflight.log`、`logs/firmware.log`；`PACKAGES_PATH` 中 UniXNUPkg/DaguPkg 各解析到**单一**来源。
6. **payload/bootimg**：改 `board.toml`（尤其 ADT 部分）后必须 `unixnu build payload` 并重出 `bootimg`，否则镜像里是旧配置；改内核参数同样要重建 payload + bootimg。
7. **状态一致性**：`unixnu status` 的 revision 报告与实际 checkout 一致；`unixnu fetch` 后 `unixnu.lock` 的 diff 可解释。
8. **外溢回归**（动了同名覆盖/脚本归属后）：换另一块板（如 alioth 示例配置）跑 `unixnu tree`，确认其 tree 不含任何 dagu 文件。
9. **defconfig 变更**：见 §4.1，必须重新生成 `.config` 再构建。

**验证环境**（Mac 侧，每个新 shell）：

```bash
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8   # 不设内核构建失败
cd /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU
python3 ./unixnu <命令> -D ../UniXNU-dagu
```

设备操作（adb/fastboot/看日志）在 Windows 侧 `D:\Users\12189\Desktop\work\deepseek\work-place\work\uinxnu-dagu-3` 进行；大文件经 `shared-folder/` 交换。

### 3.4 文档更新要求

- **文档描述现状，与代码同提交或紧随其后的 `docs:` 提交**；不允许「代码改了文档永远欠着」。
- 改动落点/路径变化后，同步更新所有引用（历史教训：`dual_sys/` 脚本搬家后 `PROJECT-GUIDE.md`、`UFS-INVENTORY.md`、porting 文档的路径全部悬空）。
- `UniXNU-dagu/docs/CONFIGURATION.md` 是**当前配置权威快照**——任何 board.toml / defconfig / 补丁序列变更后更新它。
- 移植相关改动同步更新 `porting.toml` 对应条目（findings/evidence 与代码改动一起落）。
- 新增/迁移设备专属文件后，更新 `UniXNU-dagu/AGENTS.md` 或 docs 中的「dagu 专属文件清单」，防止再次流入官方仓库。
- 提交信息记录：命令、revision、产物路径、结果、未决输入；硬件启动/存储/显示/输入/GPU 结果分开报告。
- **双主机同步**：本文件与 `docs/PROJECT-GUIDE.md` 在 Mac 与 Windows 各存一份，内容必须一致、**统一 LF**（CRLF 会在 git 上产生整文件 diff）。以 Mac 侧为权威，改完立刻 `scp` 到 Windows 根目录；只改一边 = 制造下一次矛盾。

---

## 4. 常见陷阱

### 4.1 改 defconfig 后必须重新生成 `.config`

`out/<device>/<os_profile>/<config>/.config` 是由「`config_fragments` 有序合并 + 所选 defconfig 最后应用」**生成**的快照。直接改 `UniXNU-dagu/configs/dagu_defconfig`（或 `board.toml` 的 `config_fragments`）后，**旧 `.config` 不会自动失效**——构建照旧用旧配置，改动「看起来没生效」。

- 改完 defconfig/fragments 后**显式重跑**：`python3 ./unixnu defconfig dagu_defconfig -D ../UniXNU-dagu`，再 `build kernel`。
- 验证：diff 新 `.config` 与改动前，确认目标 `CONFIG_*` 变化符合预期。
- `defconfig` 会拒绝格式错误的行（构建前报错）——不要绕过它手改 `.config`。
- 清 `UniXNU-dagu/out/dagu/` 整树后同样需要先 `defconfig` 再构建。

### 4.2 同名覆盖是静默的

- 设备 `scripts/` 与官方 `scripts/` 出现**同相对路径**时，设备副本悄悄赢，无提示、无日志。
- 只搬「专属名」文件；共享脚本若用同名覆盖，事后必须能列出当前生效的全部遮蔽清单（`find out/dagu/*/tree/scripts -type f` 与两仓库对照）。
- 遮蔽还意味着**收不到上游修复**：每次同步上游后要 diff 被遮蔽文件。
- 特别危险：遮蔽被 `components.toml` 多个 recipe 引用的全局脚本（如 `build-arm-driver.py`）→ 明令禁止（§2.7）。

### 4.3 补丁顺序依赖

- 应用顺序固定 `arch → soc → os → device`；**后层补丁可以依赖前层新增的代码块，反之必炸**（实测：`zzz-boot-progress` 插入 `sheng-platform-power` 新增的 `#if XNU_SHENG_PMGR` 块，若先应用则 `bsd/kern/bsd_init.c` hunk 失败）。
- 同一 patch 出现在两层 → 硬报错 "patch appears twice"；移动补丁层级时两处 series 必须互斥。
- 改 series 后按顺序 `git apply --check` 预演，或直接跑一次 kernel build 看 `kernel: patch *` 日志。
- 禁止保留 `series.orig` 之类备份文件混进仓库。
- 在 XNU 工作副本里导出补丁的正确姿势（上游 CONTRIBUTING）：先 build 一次准备 `tree/.cache/xnu-work` → 把要改的文件拷到临时 git 目录（保留 XNU 相对路径）→ 编辑 → `git diff` 导出 → 登记进所属 series → `./unixnu status --json` 核对顺序 → 重建内核。

### 4.4 构建树缓存与陈旧副本

- `UniXNU-dagu/out/<board>/<os>/<config>/tree/` 是**暂存树**，不是仓库；`scripts/` 为复制、其余模块为符号链接挂入。
- **复制操作从不删除陈旧副本**：文件移动/改名/删除后，旧文件仍留在 `tree/scripts/` 被构建使用。**移动或删除脚本后必须 `rm -rf out/dagu`（或至少清 `tree/scripts`）再重建**。
- `unixnu build` 的 `prepare()` 每次会重新组装 tree，但只叠加、不清理——不能指望它自愈。
- 验证产物真的更新了：每次构建后核对 `kernel.macho` 的 sha256，别被陈旧产物骗过。
- `out/` 与 `dagu-measured/images/` 合计 40+ GB，清理前确认没有需要保留的镜像。

### 4.5 其他高频坑

| 坑 | 后果 | 规避 |
|---|---|---|
| `board.toml [kernel] archives` 是**整体替换**不是追加 | 漏掉 arch 层条目导致构建缺件 | device 列表必须重复全部 arch 条目（board.toml 内注释已警示） |
| 改 `board.toml` ADT 部分未重建 payload | boot 镜像里仍是旧配置 | `build payload` + `bootimg` 是强制链路 |
| `archives` 用了 `device:` 前缀 | 解析不到（不走 `resolve_path`） | 只用裸文件名（→ `tree/scripts/`）或 `component:ID` |
| `UNIXNU_PROBE_CAVE_BASE` 未设置 | 内核构建失败 | 新 shell 先 export（§3.3） |
| 移动脚本后文档路径悬空 | 找不到工具 | 同提交更新 docs（§3.4） |
| `unixnu build`（all）含 `package` 步骤 | UniXNUPkg 移走后整体失败 | 不搬 UniXNUPkg；或显式 `build kernel firmware payload` 并写进约定 |
| 专有大文件误入库 | 污染仓库 | 只进 `.cache/firmware`，清单记 `proprietary-files.txt` |
| 顺手 `git push` | 违反推送纪律，远端出现未获准内容 | push 前必须获用户明确许可（§2.7、§3.2） |

---

## 5. 证据索引（源码位置，便于核查机制）

| 机制 | 位置 |
|---|---|
| 三棵树（root / device / tree）与本地模块布局 | `UniXNU/scripts/unixnu/config.py:7,17-19,114-165` |
| tree 组装、scripts 复制覆盖、从不删除 | `UniXNU/scripts/unixnu/tree.py:5-6,30-43,85-92` |
| `archives` 解析（裸名 → `tree/scripts/`） | `UniXNU/scripts/unixnu/kernel.py:111-173`（:162-167） |
| profile 前缀解析、`os_overrides` 合并与 `remove` | `UniXNU/scripts/unixnu/profiles.py:53-91`（:60-71） |
| 补丁序列拼接/去重/行解析 | `UniXNU/scripts/unixnu/patches.py:10-30` |
| 组件目录/板级选择 | `UniXNU/scripts/unixnu/components.py:9-49` |
| feeds 分层合并与 commit pin 优先级 | `UniXNU/scripts/unixnu/feeds.py:38-86,238-243,291-334` |
| firmware preflight 与 PACKAGES_PATH | `UniXNU/scripts/unixnu/firmware.py:23-72` |
| 默认构建步骤（含 package） | `UniXNU/scripts/unixnu/cli.py:12,153-177` |
| defconfig 合并机制 | `UniXNU/docs/zh/building.md`（§defconfig） |
| os_overrides 语义 | `UniXNU/docs/zh/reference/configuration.md:60-61` |
| commit 前缀与补丁导出流程 | `UniXNU/CONTRIBUTING.md`（§Commit messages、§Patches） |
| 迁移事故复盘（14 文件） | `UniXNU-私有设备仓库迁移方案.md` |

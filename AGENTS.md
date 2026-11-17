# AGENTS.md — dagu 设备仓库

> 本仓库是 dagu 设备的**私有专属仓库**。
> **动手改代码前先读**：[docs/AGENTS-FULL.md](docs/AGENTS-FULL.md)（完整代码修改规范）、[docs/PROJECT-GUIDE.md](docs/PROJECT-GUIDE.md)

## 三条铁律

1. **官方仓库 `UniXNU/` 零修改**——通用修复走上游 PR，不落工作区
2. **设备专属代码放本仓库**（`UniXNU-dagu/`），UEFI 板级放 `uefi-dagu/`
3. **能用机制覆盖就不改源**——同名覆盖、`os_overrides`、`feeds.toml` 覆盖

## dagu 专属文件清单

| 文件/目录 | 用途 |
|---|---|
| `board.toml` | 板级配置（组件、archives、ADT、存储几何、os_overrides） |
| `configs/dagu_defconfig` | 内核编译开关 |
| `drivers/ShengUfs/` | UFS 驱动（子模块） |
| `patches/xnu/` | XNU 补丁 + `series`（补丁顺序） |
| `package/BootLog.cpp` | 持久化日志写入器 |
| `package/native_source_storage_parent.cpp` | 存储父类注册 |
| `scripts/build-sheng-ufs-dagu.py` | UFS 驱动构建（iOS TargetConditionals + VerifiedRoot） |
| `scripts/build-sheng-platform-power-dagu.py` | PMGR shim |
| `scripts/build-arm-driver.py` | 共享驱动构建（同名覆盖：iOS TargetConditionals） |
| `scripts/build-owner-systemos-policy.py` | SystemOS 签名 |
| `scripts/audit-storage-interface.py` | ABI 审计 |
| `scripts/patch-xnu-entry-probe.py` | 入口探针 |
| `scripts/dual_sys/` | 双系统工具 |
| `scripts/prepare-dagu-firmware.py` | 固件输入准备 |
| `scripts/parse_fdt.py` | FDT 解析工具 |
| `dts/dagu.dts` | 设备树 |
| `feeds.toml` | 组件版本覆盖 |
| `docs/` | 项目文档 |

## 同名覆盖清单

| 文件 | 覆盖原因 | 上游对应 | 分叉日期 |
|---|---|---|---|
| `scripts/build-arm-driver.py` | 加 iOS TargetConditionals（190 槽 ABI） | `UniXNU/scripts/build-arm-driver.py` | 2026-11-16 |

## 关键陷阱

1. **改 defconfig 后必须 `unixnu defconfig` 重新生成 `.config`**
2. **同名覆盖是静默的**——移动脚本后清 `tree/scripts/` 再建
3. **补丁顺序**——`zzz-boot-progress` 必须在 `sheng-platform-power` 之后
4. **`os_overrides` 去重补丁**——OS series 的 `zzz-boot-progress` 已被替换

## 详细规范

见 [docs/AGENTS-FULL.md](docs/AGENTS-FULL.md)（§2 修改规则、§3 提交规范、§4 常见陷阱）。

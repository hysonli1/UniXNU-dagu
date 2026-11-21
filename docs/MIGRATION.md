# 迁移记录：官方仓库 → 私有设备仓库

**日期**: 2026-11-17
**目的**: 把 dagu 专属代码从 `UniXNU/`（官方仓库）迁移到 `UniXNU-dagu/`（私有仓库），实现官方仓库零修改。

---

## 背景

早期开发中，14 个 dagu 专属文件被直接修改/添加到官方仓库 `UniXNU/`。这违反了 UniXNU 的架构设计：
- `UniXNU/` = 通用框架（不应有设备专属代码）
- `UniXNU-dagu/` = 设备专属仓库（所有 dagu 代码应在此）

**影响**：无法公开（会污染官方仓库）、无法合并（官方更新冲突）、架构混乱。

---

## 迁移清单（14 个文件）

### A 组：新增文件（5 个，直接搬）

| 文件 | 用途 | 迁移到 |
|---|---|---|
| `scripts/build-sheng-ufs-dagu.py` | UFS 驱动构建 | `UniXNU-dagu/scripts/` |
| `scripts/build-sheng-platform-power-dagu.py` | PMGR shim | `UniXNU-dagu/scripts/` |
| `scripts/dual_sys/restore.sh` | 双系统恢复 | `UniXNU-dagu/scripts/dual_sys/` |
| `scripts/dual_sys/restore_gpt.py` | GPT 恢复 | `UniXNU-dagu/scripts/dual_sys/` |
| `scripts/dual_sys/write_gpt.sh` | GPT 写入 | `UniXNU-dagu/scripts/dual_sys/` |

### B 组：共享脚本修改（1 个，同名覆盖）

| 文件 | 修改内容 | 方式 |
|---|---|---|
| `scripts/build-arm-driver.py` | 加 iOS TargetConditionals（190 槽 ABI） | **同名覆盖**（`UniXNU-dagu/scripts/build-arm-driver.py`） |

### C 组：通用工具（3 个，搬到设备仓库）

| 文件 | 用途 | 迁移到 |
|---|---|---|
| `scripts/audit-storage-interface.py` | ABI 审计 | `UniXNU-dagu/scripts/` |
| `scripts/patch-xnu-entry-probe.py` | 入口探针（2026-11-21 删除，被 kprintf 与 zzz-boot-progress 取代） | — |
| `scripts/build-owner-systemos-policy.py` | SystemOS 签名 | `UniXNU-dagu/scripts/` |

### D 组：配置（2 个，os_overrides）

| 文件 | 修改内容 | 方式 |
|---|---|---|
| `components.toml` | 组件版本锁定 | `feeds.toml` 覆盖（待办） |
| `profiles/os/.../patches/xnu/series` | 补丁序列 | `os_overrides` 替换 |

### E 组：UEFI 代码（3 个，移到 uefi-dagu/）

| 文件 | 用途 | 迁移到 |
|---|---|---|
| `package/UniXNUPkg/Driver/AdvancedLogDxe/AdvancedLogDxe.c` | 日志导出 | `uefi-dagu/package/` |
| `package/UniXNUPkg/Library/UniXNULib/Menu.c` | UEFI 菜单 | `uefi-dagu/package/` |
| `package/UniXNUPkg/Library/UniXNULib/Ui.c` | UEFI UI | `uefi-dagu/package/` |

---

## 关键机制

### 1. 同名覆盖（build-arm-driver.py）

```
UniXNU/scripts/build-arm-driver.py          ← 官方原版（不动）
UniXNU-dagu/scripts/build-arm-driver.py    ← 修复版（iOS TargetConditionals）
         ↓ 构建树装配（tree.py: 设备仓库最后复制）
tree/scripts/build-arm-driver.py            ← 用设备仓库版本 ✓
```

**原理**：构建树的 `scripts/` 由 `UniXNU/scripts/` → `UniXNU-dagu/scripts/` 合并复制，设备仓库排最后，同名文件静默覆盖。

### 2. os_overrides（补丁去重）

```toml
# board.toml
[os_overrides."ipados-17.7.11-21H461".kernel]
patch_series = ["arch:patches/xnu/series", "soc:patches/xnu/series", "device:patches/xnu/series"]
```

**问题**：OS profile 的 `patch_series` 包含 `zzz-boot-progress.patch`，设备 series 也需要它（顺序要求：power 之后）。两层重复触发 "patch appears twice" 硬报错。

**解决**：`os_overrides` **替换** OS 层的 `patch_series`（不是 remove——remove 会清空所有补丁）。OS series 的 2 个 `component:XnuPrelink` 补丁移到设备 series。

### 3. 补丁顺序

```
arch×56 → soc×2 → XnuPrelink-security-init → XnuPrelink-sparse-index
→ sheng-platform-power → zzz-boot-progress
→ dagu-video-physical → dagu-kprintf-release → dagu-source-storage-runtime → dagu-bootlog-panic-flush
```

**约束**：`zzz-boot-progress` 必须在 `sheng-platform-power` 之后（插入其 `#if XNU_SHENG_PMGR` 块）。

---

## 验证

| 检查项 | 结果 |
|---|---|
| `UniXNU/` 与官方基线 14236be 对比 | ✅ 零修改 |
| 编译 | ✅ BUILD-EXIT=0 |
| 补丁序列 | ✅ 无重复，顺序正确 |
| 功能 | ✅ 与迁移前一致 |

---

## 教训

1. **设备专属代码应在设备仓库**——不要改官方仓库
2. **同名覆盖是标准机制**——衍生项目适配共享脚本的正当方式
3. **`os_overrides` 不等于 `remove`**——remove 清空整个 key，替换用赋值
4. **补丁分层有序**——同一补丁不能出现在两层

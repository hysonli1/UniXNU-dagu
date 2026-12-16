# `_NO_USE` — 停用实现的暂存区

本目录**不参与构建、也不参与离线门禁**：

- `scripts/dagu/check-modules.py` 遍历 `package/` 一级目录时跳过 `_NO_USE`（不会因缺 `build.mk` 报错）；
- `scripts/check-device.sh` 自动发现 `package/**/run-host-tests.sh` 时跳过 `package/_NO_USE`。

内容仅供回滚/取证；确认不再需要后可整目录删除（删除前先看下面的回滚步骤）。

## 归档清单

| 现路径 | 原路径 | 归档原因 |
|---|---|---|
| `NativeUfs/` | `package/NativeUfs/` | 旧三容器 UFS 驱动（产出 `libNativeUfs.a`），已被 Wave 2 单容器 `package/UfsDisk/`（`libUfsDisk.a`）取代；`configs/dagu_defconfig` 的 `CONFIG_XNU_NATIVE_UFS_ARCHIVE` 与 `scripts/dagu/dagu.mk` 的 include 均已切到 UfsDisk |
| `scripts/dagu-ufs-native.py` | `scripts/dagu/dagu-ufs-native.py` | 编译上述驱动的构建脚本；停止构建 NativeUfs 后无任何调用 |
| `scripts/build-owner-systemos-policy.py` | `scripts/build-owner-systemos-policy.py` | 旧三容器方案配套的 SystemOS policy 离线签名脚本，当前无任何调用 |

## 回滚

1. `git mv package/_NO_USE/NativeUfs package/NativeUfs`，并把两个脚本 `git mv` 回原路径；
2. `configs/dagu_defconfig`：恢复 `CONFIG_XNU_NATIVE_UFS_ARCHIVE="{tree}/build/dagu/libNativeUfs.a"`，注释掉 `libUfsDisk.a` 那行；
3. `scripts/dagu/dagu.mk`：注释 `package/UfsDisk/build.mk`，取消注释 `package/NativeUfs/build.mk`（注释里保留了原说明）。

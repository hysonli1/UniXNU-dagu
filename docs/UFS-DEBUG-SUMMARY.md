# UFS 存储链调试总结

**日期**: 2026-11-14 ~ 2026-11-17
**目标**: 让 XNU 通过 UFS 挂载根卷，进入用户态
**结果**: ✅ 存储链贯通，`bsd_init: done`，launchd 加载（AMFI 签名是下一个阻塞）

---

## 调试阶段总览

```
阶段 1: UFS 硬件初始化（控制器/时钟/SMMU）
阶段 2: SCSI 命令 + GPT 分区读取
阶段 3: IOBlockStorageDevice ABI 修复（190 槽）
阶段 4: 类注册 + IOMedia 创建
阶段 5: APFS 挂载 + 根卷认证
阶段 6: VerifiedRoot + Owner Root Trust（签名）
```

---

## 阶段 1: UFS 硬件初始化

### 问题 1.1: 控制器不响应

**症状**: `ver=00000000`，`hce=0`，控制器不启动

**排查**:
- 时钟未使能 → 检查 GCC/CRMU 时钟寄存器
- 电源域未上电 → 检查 PMIC 配置
- 复位未释放 → 检查 UFS PHY 复位序列

**修复**: 时钟使能 + 电源域上电 + 复位序列

### 问题 1.2: SMMU 配置错误

**症状**: DMA 传输失败，IOMMU fault

**排查**:
- `smr`/`s2cr` 寄存器配置
- Stream ID 映射
- 页表基地址

**修复**: SMMU stream ID 映射 + 页表配置

### 问题 1.3: 链路初始化

**症状**: `ufs_link_startup` 超时

**排查**: PHY 配置、速率协商

**修复**: PHY 参数调整（gear/lane/rate）

---

## 阶段 2: SCSI + GPT

### 问题 2.1: SCSI 命令超时

**症状**: `ocs=0000` 但数据不完整

**排查**: UTP Transfer Request Descriptor 配置

**修复**: UTRD 标志位修正

### 问题 2.2: GPT 读取

**症状**: 分区表为空或 CRC 错误

**排查**: LBA 0/1 读取、GPT header 验证

**修复**: 读取偏移修正

---

## 阶段 3: IOBlockStorageDevice ABI（关键！）

### 问题 3.1: vtable 槽位不匹配

**症状**: `'unsupported function' from reportMediaState`，不创建 IOMedia

**根因**: macOS SDK 的 `TargetConditionals.h` → `TARGET_OS_OSX=1` → 194 槽（含 4 个 OSX-only 方法）→ `reportMediaState` 从 179 挤到 181 → 内核调用槽 179 落在 `reportLockability`

**修复**: prepend iPhoneOS SDK 的 `TargetConditionals.h`（详见 `ABI-DISCOVERY.md`）

**验证**: `verify-abi.py` → 190/190 槽 PASS

### 问题 3.2: 符号绑定

**症状**: `Couldn't alloc class "NativeUfs"`

**根因**: `__GLOBAL__sub_I_IOBlockStorageDevice.cpp` 是局部符号 `t`，链接失败

**修复**: `llvm-objcopy --globalize-symbol`

---

## 阶段 4: 类注册 + IOMedia

### 问题 4.1: 静态初始化时序

**症状**: 类注册失败，`preModLoad() wasn't called`

**根因**: `__mod_init_func` 被移除后，静态初始化未执行

**修复**: `native_source_storage_start()` 钩子（sheng 模式）：
```
preModLoad(g_kernel_kmod_info.name)
  → native_storage_base_init()
  → native_storage_ufs_init()
postModLoad(handle)
```

### 问题 4.2: kmod 名称不匹配

**症状**: `Can't record classes for kext - kext not found`

**根因**: `preModLoad("org.unixnu.dagu.NativeUfs")` 与实际 kmod 名不匹配

**修复**: 用 `g_kernel_kmod_info.name`

### 问题 4.3: 重复初始化

**症状**: 3× `preModLoad() wasn't called` + `Kernel data abort`

**根因**: `validate()` 里重复运行静态初始化

**修复**: 移除重复初始化块

---

## 阶段 5: APFS + 根卷认证

### 问题 5.1: 根哈希认证失败

**症状**: `rootvp not authenticated after mounting @bsd_init.c:1105`

**根因**: `require_rootauth=TRUE`（iPadOS），`autherr≠0`（无 auth-blob），`owner_authorized=0`（无 VerifiedRoot）

**日志**:
```
apfs_extract_root_hash_arm:13275: could not retrieve system-volume-auth-blob from device tree
import_iboot_forwarded_roothash:3496: apfs_extract_root_hash_and_manifest failed: No such file or directory (2)
is_root_hash_authentication_required:555: disk3s1 Root Volume, root hash authentication is required
```

### 问题 5.2: `rd=md0` 旁路测试

**测试**: 加 `rd=md0` boot-arg → `bsd_rooted_ramdisk()` 返回 true → 跳过认证

**结果**: 认证消失 ✅，但 `IOFindBSDRoot: specified root memory device "md0"` → root 指向不存在的 RAM 盘 ❌

**结论**: 快速确认了认证是唯一阻塞点，但 `rd=md0` 语义不匹配

---

## 阶段 6: VerifiedRoot + Owner Root Trust（签名）

### 问题 6.1: 缺少签名策略

**症状**: `native_verified_block_root_authorized` 未定义

**修复**:
1. 构建 `kits/VerifiedRoot` 宿主库（`verified-root.dylib`）
2. 生成 RSA-3072 密钥对
3. 从 IPSW 提取 OS + SystemOS 卷镜像
4. 签名 block table（`build-owner-os-policy.py` / `build-owner-systemos-policy.py`）
5. 构建 `libVerifiedRootProbe.a`（70MB）
6. 链入内核

### 问题 6.2: `CONFIG_XNU_*` 宏映射失效

**症状**: defconfig 加了 `CONFIG_XNU_OWNER_ROOT_AUDIT=y` 但编译参数是 `XNU_OWNER_ROOT_AUDIT=0`

**根因**: `.config` 是旧的（改 defconfig 后没跑 `unixnu defconfig`）

**修复**: 重新生成 `.config`（**关键教训**）

### 问题 6.3: 构建约束不认 `NATIVE_UFS`

**症状**: `build-xnu-4k-baseline.sh` 约束 `XNU_OWNER_ROOT_TRUST=1` 要求 `NATIVE_VIRTIO_BLOCK=1` 或 `SOURCE_STORAGE=1`

**修复**: 加 `CONFIG_XNU_SOURCE_STORAGE=y`（纯约束开关，内核代码零引用）

### 问题 6.4: VirtioMmioBlock 未链入

**症状**: `native_verified_block_root_authorized` 仍缺失

**根因**: `NATIVE_VIRTIO_BLOCK=0` → archive 不被链入

**修复**: `CONFIG_XNU_NATIVE_VIRTIO_BLOCK=y` + verified bundle 路径

### 问题 6.5: VirtioMmioBlock ABI 不一致

**症状**: `IOBlockStorageDevice::doLockUnlockMedia` 等未定义

**根因**: VirtioMmioBlock 用 macOS TargetConditionals 编译（194 槽），与我们的 190 槽基类不匹配

**修复**: `build-arm-driver.py` 加 iOS TargetConditionals

### 问题 6.6: `boot_progress_poll` 缺失

**症状**: 链接错误

**根因**: `NATIVE_UFS_SOURCE_API` 路径用强引用，source runtime archive 应提供 weak no-op

**修复**: `native_source_storage_parent.cpp` 加 weak no-op

---

## 关键教训

| 教训 | 说明 |
|---|---|
| **SDK ≠ 真机** | macOS SDK 的 TargetConditionals 导致 ABI 完全不同 |
| **改 defconfig 必须重新生成 .config** | `unixnu build kernel` 读 `.config` 不读 defconfig |
| **静态分析 > 动态观测** | kernelcache 包含所有信息，不需要 QEMU |
| **签名链路复杂但必要** | VerifiedRoot 需要密钥/策略/probe 三件套 |
| **约束检查是门卫** | `build-xnu-4k-baseline.sh` 的约束必须满足 |
| **weak import 是双刃剑** | 解决链接问题但掩盖功能缺失 |

---

## 最终状态

```
UFS 控制器 → SCSI → GPT → IOMedia → APFS → 根卷挂载 → bsd_init: done
                                                    → launchd 加载
                                                    → AMFI 签名拒绝（下一个阻塞）
```

**BootLog 持久化日志**已就绪（panic flush 落盘），后续调试不再翻拍屏幕。

# IOBlockStorageDevice 190 槽 ABI 定位方法

**日期**: 2026-11-16
**目标**: 从 iOS 17.7.11 真实 kernelcache 中提取 `IOBlockStorageDevice` 的完整 vtable 布局
**方法**: 纯静态分析（radare2 + kernelcache，无需虚拟机/运行时观测）

---

## 问题背景

| 项目 | macOS SDK 编译 | 真实 iOS 17.7.11 |
|---|---|---|
| `TARGET_OS_OSX` | 1 | 0 |
| vtable 槽数 | 194 | **190** |
| `reportMediaState` 槽位 | 181 | **179** |
| 差异原因 | 4 个 OSX-only 方法插入 | 无 |

4 个 OSX-only 方法（`doLockUnlockMedia`、`reportLockability`、`reportPollRequirements`、`doDiscard`）在 macOS SDK 下编译进类，把 `reportMediaState` 从 179 挤到 181。

**症状**：内核 kext 调用槽 179 → 落在 `reportLockability` 默认实现 → 返回 `kIOReturnUnsupported` → "unsupported function from reportMediaState" → 不创建 IOMedia → 根挂载失败。

---

## 定位方法

### 工具链

| 工具 | 用途 |
|---|---|
| `radare2` (`/opt/local/bin/r2`) | 反汇编 kernelcache |
| `llvm-objdump` | 交叉验证 |
| Python 脚本 | 批量提取槽位、比对 vtable |

### 数据源

```
out/ipsw/21H461/kernelcache.decompressed
sha256: f18b4df8...
```

### 步骤 1：定位 IOStorageFamily kext

从 kernelcache 的 prelink info 中找到 IOStorageFamily：

```
kext@0xfffffff005283580
  __TEXT_EXEC:  0xfffffff00596c000, size 0x14358
  __DATA_CONST: 0xfffffff006cb3200, size 0x5c10
```

### 步骤 2：找 `checkForMedia` 调用点（关键锚点）

```
字符串 xref: "checkForMedia" → 0xfffffff0059708d4
调用点: 0xfffffff00597088c

反汇编:
  ldr x8, [x20, #0x598]   ← 槽偏移 0x598 = 1432 字节
  blr x8                   ← 间接调用
```

**0x598 / 8 = 179** — `reportMediaState` 的真实槽位！

### 步骤 3：批量提取所有调用点

`trace-slots.py` / `wide-slots.py`：
- 扫描 `__TEXT_EXEC` 段的所有 `ldr` + `blr` 指令对
- 提取 `ldr` 的立即数偏移 → 除以 8 → 槽位号
- 与函数名交叉验证

### 步骤 4：从调用点反推完整 vtable 布局

`compare-original-table.py`：
- 从 kext 的 `__DATA_CONST` 段提取 vtable 原型
- 与调用点的槽位号逐一比对

### 步骤 5：验证（verify-abi.py）

**RESULT: PASS — 190/190 slots, all key slots match**

关键槽位验证：

```
doEjectMedia:            168 ✓
doFormatMedia:           169 ✓
doGetFormatCapacities:   170 ✓
doSynchronizeCache:      171 ✓
getVendorString:         172 ✓
getProductString:        173 ✓
getRevisionString:       174 ✓
getAdditionalDeviceInfo: 175 ✓
reportBlockSize:         176 ✓
reportEjectability:      177 ✓
reportMaxValidBlock:     178 ✓
reportMediaState:        179 ✓  ← 关键！
reportRemovability:      180 ✓
reportWriteProtection:   181 ✓
getWriteCacheState:      182 ✓
setWriteCacheState:      183 ✓
doAsyncReadWrite:        184 ✓
requestIdle:             185 ✓
doUnmap:                 186 ✓
doSetPriority:           187 ✓
doSynchronize:           188 ✓
doGetProvisionStatus:    189 ✓
```

---

## 为什么不需要虚拟机

早期 `PROJECT-GUIDE.md` 记载需要 QEMU 运行时观测（`gdb-stop.json`）——那是动态观测路线。我们走的是**纯静态分析**：

| 方法 | 工具 | 依赖 | 结果 |
|---|---|---|---|
| 动态观测 | QEMU + GDB | 虚拟机、gdb-stop.json | 没走 |
| **静态分析** | **radare2 + kernelcache** | **无** | **✅ 走通** |

**关键洞察**：iOS 真实 kernelcache 包含完整的 vtable 和调用点——不需要运行时观测，直接从二进制反汇编提取。

---

## 核心脚本（Mac `/tmp/`）

| 脚本 | 功能 |
|---|---|
| `compare-original-table.py` | 提取 kext vtable 原型 |
| `trace-slots.py` | 扫描调用点的槽位偏移 |
| `wide-slots.py` | 修复索引 bug 后的版本 |
| `find-callsite7.py` | 定位 `checkForMedia` 调用 |
| `verify-abi.py` | 最终验证：190/190 PASS |

### 脚本 bug 修复记录

| bug | 症状 | 修复 |
|---|---|---|
| `words[m]` → `words[i+m]` | 索引错误 | 修正偏移计算 |
| `gp_end = m` → `gp_end = i+m` | 边界错误 | 修正范围 |
| 字符串 xref needle | lo12 取子串而非起始 | 用完整格式串起始 |
| `ldr`/`blr` mask | opcode 和 imm 混用 | 分开检查 |

---

## 编译修复

`build-sheng-ufs-dagu.py` 里 prepend iPhoneOS SDK 的 `TargetConditionals.h`：

```python
ios_tc = out / "include-ios"
ios_tc.mkdir(parents=True, exist_ok=True)
_sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
shutil.copyfile(Path(_sdk) / "usr/include/TargetConditionals.h", ios_tc / "TargetConditionals.h")
# 在 include 路径中优先于 storage-abi/include
```

---

## 教训

1. **静态分析 > 动态观测**——kernelcache 包含所有信息，不需要跑起来
2. **调用点是锚点**——`ldr + blr` 指令对直接暴露槽位号
3. **SDK ≠ 真机**——macOS SDK 的 `TARGET_OS_OSX=1` 和真实 iOS 的 `TARGET_OS_OSX=0` 导致类布局完全不同
4. **必须用 iOS SDK 的 TargetConditionals**——编译驱动时 prepend 到 include 路径

# BootLog 持久化日志系统总结

> **文档定位**：BootLog 持久化日志架构与取日志流程。**当前状态见 `_work/modules/kernel/status.md`**；日期/环境以文中标注为准（旧文档可能来自旧机器环境）。

**日期**: 2026-11-17
**目的**: 内核日志写入 UFS，测试后取回完整文本（替代翻拍模糊照片）
**状态**: ✅ 完成（含 panic flush 落盘）

---

## 架构

```
内核 kprintf/printf/IOLog
    ↓ 自动进 msgbufp（bsd/sys/msgbuf.h 环形缓冲，~128 KiB）
BootLog 写入器（每 50ms 一轮）
    ↓ native_ufs_log_write()（驱动原语，probe=15 已实测）
UFS 日志窗（unixnu 分区尾部 32 MiB）
    ↓ TWRP: dd if=/dev/block/by-name/unixnu bs=4096 skip=12574720 count=8192
    ↓ adb pull → read-sheng-log.py --decode
bootlog/untagged-XXXXXX/
├── header.txt    ← boot_id、rounds、state（5=panic 落盘）
├── msgbuf.txt    ← 完整 kmsg 文本
└── latest.txt
```

---

## 日志窗布局

| 区域 | 块范围 | 大小 | 内容 |
|---|---|---|---|
| header | 0 | 4 KiB | magic、boot_id、写入状态 |
| msgbuf | 1-32 | 128 KiB | 内核消息流（msgbufp 副本） |
| text slots | 33+ | 可变 | 诊断文本槽（最小版未用） |

**写入策略**: 每轮只写"变化的块"，header 最后写——读取器永不信任未完成的轮次。

---

## 组件清单

| 文件 | 说明 |
|---|---|
| `UniXNU-dagu/package/BootLog.cpp` | 写入器（header v5 + msgbuf + panic flush） |
| `UniXNU-dagu/drivers/ShengUfs/NativeUfs.cpp` | `boot_log_tick(0)` 挂载点 |
| `UniXNU-dagu/patches/xnu/dagu-bootlog-panic-flush.patch` | panic flush 钩子 |
| `docs/bootlog-tools/read-sheng-log.py` | 解码器（sheng 现成，Windows 兼容已修） |
| `docs/bootlog-tools/pull-bootlog.py` | 一键取日志+解码脚本 |

---

## 使用方法

### 一键取日志

```bash
# 1. 手动进 bootloader 模式（电源键+音量下）
# 2. 一键执行
python3 docs/bootlog-tools/pull-bootlog.py
```

脚本自动完成：`fastboot boot TWRP` → `adb dd` → `adb pull` → `read-sheng-log.py --decode`

### 手动步骤

```bash
# 启动 TWRP
fastboot boot tools/twrp/RE0479boot/boot.img

# 提取日志（尾部 32 MiB）
adb shell dd if=/dev/block/by-name/unixnu bs=4096 skip=12574720 count=8192 of=/tmp/bootlog.bin

# 拉取到主机
adb pull /tmp/bootlog.bin

# 解码
python3 docs/bootlog-tools/read-sheng-log.py --decode bootlog.bin --out bootlog/
```

### 输出文件

| 文件 | 内容 |
|---|---|
| `header.txt` | `boot_id`（区分每次启动）、`rounds`（写入轮次）、`state`（2=正常写入，5=panic 落盘） |
| `msgbuf.txt` | 完整 kmsg 文本（含时间戳） |
| `latest.txt` | 最新消息 |

---

## Panic flush 机制

### 问题

panic screen 被禁用（padding cave 被占），`boot_log_panic_flush` 无人调用 → panic 前的日志丢失。

### 修复

`dagu-bootlog-panic-flush.patch` — 在 `panic_trap_to_debugger()` 入口挂 `boot_log_panic_flush()`：

```c
panic_trap_to_debugger(...) {
    extern void boot_log_panic_flush(void) __attribute__((weak_import));
    if (boot_log_panic_flush) boot_log_panic_flush();
    // ...
}
```

**weak import**: 未链接 BootLog 时是 no-op，不影响其他构建。

### 效果

panic 发生时 → msgbuf 剩余内容 + panic 文本 **全部落盘**（`state=5`）。

---

## 验证结果

| 指标 | 结果 |
|---|---|
| 完整 kmsg 文本 | ✅ 329 行（上电到 panic） |
| panic 落盘 | ✅ `state=5` |
| AMFI 全文捕获 | ✅ |
| 写入间隔 | 50ms |
| 消息区 | 128 KiB（不溢出） |
| 时间戳 | ✅ 全程连贯 |

### 验证日志（boot_id=876341819）

```
bsd_init: done                                          ✅
NativeUfs: OS volume 04769D26... ready                  ✅
attempting to load /sbin/launchd                        ✅
AMFI: '/sbin/launchd': unsuitable CT policy 0            ❌
AMFI: hook..execve() killing pid 1: dyld signature      ← PANIC
[boot_log] panic flush: round 0, uptime 0s              ✅ 落盘标记
```

---

## 技术细节

### 消息源

`msgbufp`（`bsd/sys/msgbuf.h`）— **内核自带**，IOLog/printf 自动进它，零 XNU 补丁。

```c
struct boot_log_msgbuf {int msg_magic, msg_size, msg_bufx, msg_bufr; char *msg_bufc;};
extern struct boot_log_msgbuf *msgbufp;
```

### 写入原语

`native_ufs_log_open/write/sync` — NativeUfs.cpp 提供，probe=15 已实测。

### 挂载点

`native_source_storage_start()` 尾部（sheng 同款钩子）：

```cpp
// NativeUfs.cpp
IOLog("NativeUfs: driver started\n");
extern void boot_log_tick(unsigned);
boot_log_tick(0);
```

### 写入器线程

```c
// 每 50ms 一轮
for (;;) {
    if (boot_log_panicked) return;
    uint32_t n = copy_msgbuf(boot_log_buffer);  // 拷贝 msgbufp
    // 写入 msgbuf blocks
    // 写入 header（最后）
    IOSleep(LogPeriodMs);  // 50ms
}
```

### BootLog.cpp 的手动声明

**问题**: 内核头文件 C++/C 链接冲突（`libkern.h` vs `misc_protos.h`）

**解决**: 手动声明 8 个函数 + `extern "C"` 包裹

**为什么**: 内核头文件设计缺陷，无法修改；编译为 C 也有类型冲突（`copyinstr` 签名不同）

---

## 性能

| 指标 | 值 |
|---|---|
| 写入间隔 | 50ms |
| 每轮写入 | ~25 KiB（msgbuf 变化部分） |
| CPU 开销 | 极低（IOLock + memcpy） |
| UFS 写入量 | ~500 KiB/s（30 秒启动 ≈ 15 MiB） |

---

## 已知限制

| 限制 | 说明 |
|---|---|
| 无 text slots | 最小版只写 msgbuf，不写诊断文本槽 |
| 无 UEFI 日志 | UEFI RAM 日志（0x9E400000）未拷贝（后续优化） |
| 无导出功能 | 不支持 export blob（渲染缓存等） |
| msgbuf 溢出 | 超过 128 KiB 的旧消息会丢失（目前不溢出） |

---

## 后续优化

1. **UEFI RAM 日志拷贝**（0x9E400000 → 日志窗独立槽）
2. **text slots**（诊断页面文字）
3. **stream ring 模式**（msg_mode=1，只写增量）
4. **自动循环脚本**（开机 → 测试 → 取日志 → 解码）

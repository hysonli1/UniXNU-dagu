# package/core/Common/bootlog — 持久化内核日志（BootLog）

把内核 `msgbuf`（`dmesg` 的那份）持续写到 UFS 的保留窗口里，使得**机器死机、panic、甚至直接断电之后**，回到 TWRP 仍能把最后一段内核日志取出来。

本板没有串口控制台，也没有 iBoot/DT 的 panic pram 区，所以这条通道是**唯一的持久化内核日志来源**。

## 文件

| 文件 | 作用 |
|---|---|
| `BootLog.cpp` | 全部实现：窗口打开、环形流写入、双槽提交、状态块、panic 两阶段 |

本文件**不是** `libCommon.a` 的成员：`scripts/dagu/dagu-ufs-disk.py` 把它当外部对象编成
`BootLog.o`，与 `package/drivers/UfsDisk/` 的各层对象一起打进 `{tree}/build/dagu/libUfsDisk.a`
（UFS 驱动与日志窗口必须在同一个 kext 里）。对 UFS 的依赖是
`package/drivers/UfsDisk/compat/UfsLogWindowBridge.cpp` 提供的五个 weak 符号：

```c
native_ufs_log_open(first_lba, blocks, &why)
native_ufs_log_write(rel_block, blocks, src)
native_ufs_log_read (rel_block, blocks, dst)     // 读口，供"读回上一轮 header"
native_ufs_log_sync()
native_ufs_log_panic()                            // panic 路径专用（不走 host 锁）
```

**窗口只由本文件的 `boot_log_prepare()` 打开**：它在内部调 `native_ufs_log_open()`，同时注册
日志写栅栏；bridge 对第二次 open 回 `"already open"`。所以外部（包括 UFS 自己的启动代码）
**不要**先显式 open 一次——那样 writer 会在 `while (!boot_log_prepare())` 里饿死一整轮启动。
UFS 侧的顺序是 `boot_log_prepare()` → `boot_log_mark_boot()` → `boot_log_tick(0)`。

## 窗口布局（`unixnu` 分区最后 32 MiB = 8192 个 4 KiB 块，4 KiB 块）

```text
block 0        主 header        SHLOG001 / version=6 / 双槽提交的主槽
block 1..256   消息区 1 MiB     正常启动：环形字节流（msg_mode=1）
                                panic：整份线性转储（msg_mode=0）
block 257..272 slot 区 64 KiB  **v6 格式保留区**，任何代码都不写（slot_count 恒为 0）
block 273      状态块           SHLOGST1，每秒写一次，独立于消息区
block 274      备份 header      上一次提交的那份
```

窗口本身是 `unixnu` 末尾的 `UFSDISK_BOOTLOG_BLOCKS_4K = 8192` 块（32 MiB），紧接在它下面还有
256 MiB 的 export 窗口；两者都在 `package/drivers/UfsDisk/` 那一个写栅栏窗口内。

**窗口定位**：`first_lba` 字段是**整盘绝对 4 KiB LBA**，不是分区内偏移。取数用「分区最后 32 MiB」最稳：

```bash
skip = (blockdev --getsize64 /dev/block/by-name/unixnu − 8192*4096) / 4096
```

## 写入逻辑

- **正常路径**（每 400 ms，有新字节才写；周期可用 `dagu-log-period-ms` 覆盖）
  1. `ring_append()` 计算 `msgbuf` 新增的 `n` 字节，拷进内存影子环的 `head % cap`；
  2. `ring_commit()` 只写被覆盖到的整块；
  3. `commit_header()` 提交 header：先把当前主槽备份到 block 274 并 sync，再写新主槽、sync、**回读比对**。
     头部带 `hdr_seq / hdr_crc / hdr_commit('COMT') / hdr_prev_crc`，写到一半掉电时读侧会退回备份槽。
- **状态块**（每 1 s）：`boot_index / state / rounds / write_errors / panic_attempts / uptime_ms / msg_head / msg_bufx / sum`。
  它**不依赖消息区**，所以「消息区写不进去」时仍能证明本次启动活到了第几秒。
- **错误处理**：I/O 失败按 400 ms → 5 s 指数回退，**永久重试**（不因为几次失败就停掉整个日志）。

## panic 路径（两阶段，所有写都检查返回值）

```text
panic()
 └─ patches/xnu/dagu-log-kprintf-panic.patch
     ├─ panic_trap_to_debugger() 首行 → boot_log_panic_flush()
     │     ├─ 状态块 state=4 (StPanicEntering, PANIC-BEGIN)，重试 3 次   ← 最小的、最可能成功的证据
     │     └─ 消息区线性转储 + 文本  → state=5 (StPanicFlushed)
     ├─ Debugger() → boot_log_panic_flush_text(2)
     └─ SavePanicInfo() → boot_log_panic_flush_text(3)   → state=6 (StPanicTextFlushed)
```

panic 之后 header 的 `msg_mode` 会被置为 `0`，解码器只读 `msg_bytes` 字节（**一份**完整正文 + panic 文本 + 回溯），不会把环形与线性混读。

## boot args

| 参数 | 作用 |
|---|---|
| `log=1` | **必须**；否则 writer 直接不启动 |
| `msgbuf=1048576` | 内核消息环大小（上限 `MAX_MSG_BSIZE` 也是 1 MiB） |
| `dagu-watch=1` | 每 5 秒打一行 `[dagu] beat t=… rounds=… head=…`，区分「内核安静」与「内核挂死」 |
| `dagu-log-period-ms=<50..5000>` | writer 的消息区提交周期，默认 400 ms；越界值被忽略。硬复位时最多丢这一段 |

## 读取

```bash
# 1) 取窗口（设备在 TWRP）
python3 /Users/lihaisong/Desktop/work/unixnu/tools/pull-bootlog_v1.py --no-reboot

# 2) 或手工解码已保存的窗口
python3 /Users/lihaisong/Desktop/work/unixnu/tools/read-dagu-log.py --decode log.bin --out DIR

# 3) 只看状态块与提交完整性
python3 /Users/lihaisong/Desktop/work/unixnu/tools/read-dagu-log.py --dump-state log.bin
```

产物：`msgbuf.txt`（内核日志）、`state.txt`（状态块）、`header.txt`（含 `slot0_committed/crc_ok`）、`crash.ips`（若有）。

## `state` 取值

| 值 | 枚举名 | 含义 |
|---|---|---|
| 0 | `StBlank` | 空白（本次没写过） |
| 1 | `StBootStarted` | 只写了启动锚点 |
| 2 | `StRoundCommitted` | 正常运行中（最近一轮已提交） |
| 3 | `StWriteError` | 有写错误（看 `write_errors`） |
| 4 | `StPanicEntering` | panic 开始写，但后续没成功 |
| 5 | `StPanicFlushed` | panic 消息区已落盘 |
| 6 | `StPanicTextFlushed` | panic 文本/回溯已落盘 |

## 判读速查

- `boot_index` 与上一次相同 ⇒ **这份窗口不是本次启动的**（stale），不要拿它分析本次崩溃；
- `prev_state / prev_uptime_s` ⇒ 上次死在哪一步、活了多久；
- `msg_resyncs > 0` ⇒ writer 被饿死过，流里有洞；
- 首行是半句 ⇒ 正常（环形流从行中间开始），解码器会丢掉首个半行。

## 已知限制

1. **无逐块校验**：正常环形流只有 header 一个 CRC，环中间若有半块坏数据检不出来（尾部半块靠解码器剥 NUL / 丢半行处理）；
2. `log=1` 未开时什么都不写；
3. 窗口打开**之前**的 panic 无处可写（此时只有屏幕）；
4. 非 panic 类死机（自旋、断电、硬件异常）只能靠 400 ms 快照 + 1 s 状态块兜底，最多丢约 1 秒。

## 相关

- XNU 侧钩子：`patches/xnu/dagu-log-kprintf-panic.patch`（`panic_trap_to_debugger` / `Debugger` / `SavePanicInfo` + 64 KiB panic 文本缓冲）
- 启动点：`package/drivers/UfsDisk/iokit/UfsBootstrap.cpp`（UFS 驱动启动序列里 `boot_log_prepare()` →
  `boot_log_mark_boot()` → `boot_log_tick(0)` → `startStoreTelemetry()`，与老驱动
  `NativeUfs::startRoot()` 的顺序一致；老实现已归档到 `package/_NO_USE/NativeUfs/`）
- 窗口与栅栏归属：`package/drivers/UfsDisk/compat/UfsLogWindowBridge.cpp`（`native_ufs_log_*` 的唯一实现）
- **顺序要求**：任何依赖日志的子系统（如 GPU）必须在 UFS 之后启动，否则它崩在窗口打开之前就什么都留不下。
- 生命周期与调试入口：`package/drivers/Adreno650/PLAN.md`、`package/drivers/Adreno650/ARCHITECTURE.md`

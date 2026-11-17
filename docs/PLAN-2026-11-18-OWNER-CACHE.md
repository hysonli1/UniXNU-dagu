# 计划书：owner cache union 启用 + panic 落盘（2026-11-18）

> 状态：**待批准执行**（P0 起可立即开工）。本文是后续任务的计划书，可按实际情况修正；
> 修正时请同步更新「§8 变更记录」。权威工作区为 Mac
> `/Users/mymac/Desktop/work/unixnu-dagu-3`，Windows 侧只做设备操作与中转。

## 0. 本轮结论（一句话）

当前启动卡点不是 AMFI、不是信任缓存、也不是存储：**libignition 在容器里找不到
role 0x10(PREBOOT) 卷，于是不 graft cryptex，dyld 拿不到 shared cache，
`/usr/lib/libSystem.B.dylib` 加载失败，pid 1 退出**。官方对这一局面的解法是 arch 层
`offline-owner-*` 家族（把 SystemOS 卷只读 union 挂到 `/` 并跳过 ignition），补丁**已在
内核源码里**，只是四个 `XNU_OWNER_*` 宏为 0 被编译掉。

## 1. 范围

- **任务 A（主）**：启用 owner cache union，让 launchd 能拿到 dyld shared cache。
- **任务 B（次）**：让 panic 正文/栈落进持久化 bootlog 窗口。
- **不在本轮**：制造真正的 Preboot 卷；Data 卷持久化（见 §5 M2）；GPU/输入/显示；双系统工具。

## 2. 根因与证据（只列判定所需的硬证据）

| 结论 | 证据 |
|---|---|
| `handle_get_dev_by_role` 是 21H461 的 **Apple APFS kext** 打印 | XNU 源码 0 命中；字符串在 `kernel/kernel.macho` fileoff 98044686，属 `com.apple.filesystems.apfs` __TEXT（`kernel.json` extents） |
| 该失败**不致命**，致命的是 dyld 无 cache | 日志顺序：`ignition boot failed: 2` → 继续 → `Library not loaded: /usr/lib/libSystem.B.dylib (no such file, no dyld cache)` → `pid 1 exited` |
| 容器天生没有 Preboot 卷 | 容器来自 IPSW 的 OS DMG（`DawnUpdate21H461.J120J121J207J208OS`, UUID `04769D26…`），只有 System 卷；`root_match_volume_uuid` 即取自该 DMG。官方文档无「必须提供 Preboot」条款，也无 preboot 替代路径章节 |
| 官方解法 = owner cache mount + union + skipIgnition | `bsd/kern/kern_exec.c:7052 native_owner_cache_prepare`（唯一调用 `:8189`）；`:7166-7170` `dyld_flags |= 8`，注释「bit 3 selects no ignition」；失败 `:8192 panic("offline owner SystemOS mount failed: %d")` |
| 编译门槛已全部满足，只差宏 | `-D DEVELOPMENT`（`config/MASTER:645`）、`-D CONFIG_UNION_MOUNTS`（`config/MASTER:147`）、`CONFIG_CSR` 未定义；`.config` 缺 4 个 `CONFIG_XNU_OWNER_*` |
| dagu **有** owner 签名的 root，钩子认 UFS 窗口 | `build-sheng-ufs-dagu.py:149` 传 `-DNATIVE_VERIFIED_BLOCK=1`；内核符号 `_native_ufs_block_authenticates`、`_native_verified_block_*` 存在；`NativeVirtioBlock.cpp:285-295` weak 桥到 `NativeUfs.cpp:2411`；启动日志无 `no valid root manifest in userdata` |
| 屏幕上那个 panic 是**自伤** | `board.toml:109` 的 `native-ufs-probe=12` → `NativeUfs.cpp:2794-2811` `mediaReportThread()` 最后 `panic("%s", gMediaReport)`；`:3015-3022` 起始失败也 panic |
| 同款失败已在三块板复现并被同款解法解决 | dizi `docs/devices/dizi.md:211-212`、marble `docs/devices/marble-milacy.md:220/247`、e5 `docs/devices/e5.md:356/358/384` |

## 3. 任务 A：启用 owner cache union

### A0 前置修正（必须，否则改动「看起来没生效」）

1. **`.config` 陈旧**：`configs/dagu_defconfig` 在 18:00 加了 `CONFIG_XNU_SHENG_PMGR=y`，
   而当前产物是 17:46 的 `.config` 生成的（`bsd_init.o.json` 实测 `XNU_SHENG_PMGR=0`）。
   → 每次改 defconfig/fragments 后**必须**重跑 `unixnu defconfig`。
2. **产物记账不一致**：`payload.json`(01:05) ≠ `payload.img`(01:18)；`boot.json` 指
   `boot/boot-ui4.img`，`boot/boot.img` 已旧。→ 本轮 kernel/payload/boot 必须同一次构建产出，
   并重新记录三者 sha256。

### A1 defconfig 改动（`UniXNU-dagu/configs/dagu_defconfig`）

在 `CONFIG_XNU_OWNER_ROOT_TRUST=y`（第 23 行）之后追加：

```ini
# Owner cache: mount the SystemOS volume read-only as a union over / and skip ignition,
# so dyld finds the shared cache the OS DMG does not carry on the root volume.
CONFIG_XNU_OWNER_CACHE_MOUNT=y
CONFIG_XNU_OWNER_CACHE_STARTUP=y
CONFIG_XNU_OWNER_UNION_SYSTEMOS=y
CONFIG_XNU_OWNER_BOOT_MANIFEST=y
```

说明：
- `CACHE_STARTUP` 负责 `dyld_flags |= 8`（skipIgnition），这是绕过 preboot 的关键；
- `BOOT_MANIFEST` 让内核在 `/chosen` 里发布 `boot-manifest-hash`，避免后续用户态
  `mount(8)` 以 66 退出（dizi 同类记录）；
- 暂**不开** `XNU_OWNER_CACHE_CARRIER`：它在 `vm_unix.c` 里对 shared-cache 映射做附加授权
  （soft，失败 EPERM）。若 A7 出现 EPERM/映射被拒再加；
- 暂**不开** `XNU_OWNER_DATA_MOUNT` / `CONFIG_XNU_NATIVE_RAM_BLOCK`（见 M2）；
- 卷 UUID 有代码默认值（`kern_exec.c:7062` `#ifndef XNU_OWNER_CACHE_VOLUME_UUID "8846FE78…"`），
  board.toml 可不写；若要让 `kernel.py:59-73` 显式传参，可加
  `[root] systemos_volume_uuid = "8846FE78-2910-4297-AF97-D59BB6F8FC16"`（可选，非必需）。

### A2 board.toml 改动（第 109 行）

```toml
kernel_args = ["-v", "serial=3", "native-ufs-root=1", "native-ufs-diagnostics=1", "log=1"]
```

删除 `native-ufs-probe=12`：它是诊断自伤（每次启动 1–20 s 后必 panic），会掩盖真实结局。
需要 media report 时临时加回，不要留在常驻配置里。

### A3 诊断补丁（新增 `patches/xnu/dagu-owner-cache-report.patch`，登记进 device series）

理由：owner cache 失败是**硬 panic**（EAUTH=80），没有读数就只能盲猜。两个 hunk：

hunk 1 — `bsd/kern/bsd_init.c`，在 `bsd_init_kprintf("done\n");` 前打印根卷判定：

```c
#if defined(XNU_OWNER_CACHE_MOUNT) && XNU_OWNER_CACHE_MOUNT
	{
		extern volatile int native_owner_root_readonly;
		extern volatile int native_owner_root_decision;
		extern volatile int native_owner_root_apple_autherr;
		kprintf("dagu: owner root ro=%d decision=%d autherr=%d\n",
		    native_owner_root_readonly, native_owner_root_decision,
		    native_owner_root_apple_autherr);
	}
#endif
```

hunk 2 — `bsd/kern/kern_exec.c`，把 `if (error) panic(...)` 扩成先打印再 panic：

```c
	if (error) {
		kprintf("dagu: owner cache failed err=%d stage=%d mount=%d ro=%d auth=%d dev=%s\n",
		    error, native_owner_cache_stage, native_owner_cache_mount_status,
		    native_owner_cache_readonly, native_owner_cache_authorized,
		    native_owner_cache_device_path);
		panic("offline owner SystemOS mount failed: %d", error);
	}
```

（若与 arch 层补丁上下文冲突，改为在 `bsd_init` 末尾打印 `native_owner_cache_*` 的上一次快照。）

series 位置：放在 `dagu-bootlog-panic-flush.patch` 之前、`dagu-source-storage-runtime.patch` 之后。

### A4 构建（Mac，后台 job，不要 sleep 轮询）

```bash
# 工具链：clang/ld.lld 取 15（CLANGPDB 要求同版本），llvm-objcopy 取 23（MachO 支持）
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export CLANG_BIN="$HOME/env-llvm15/bin"
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8
cd /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU
OUT=../UniXNU-dagu/out          # 必须显式给 --out，否则产物落到 UniXNU/out
python3 ./unixnu defconfig dagu_defconfig -D ../UniXNU-dagu --out "$OUT"   # 改过 defconfig 才需要
python3 ./unixnu build kernel  -D ../UniXNU-dagu --out "$OUT"
python3 ./unixnu build payload -D ../UniXNU-dagu --out "$OUT" --unique-chip-id ac6ddcb54ddd360b
python3 ./unixnu bootimg       -D ../UniXNU-dagu --out "$OUT" --uefi ../uefi-dagu \
    --dtb ../uefi-dagu/Resources/DTBs/dagu.dtb --target RELEASE
```

固件未改动，本轮**跳过** `firmware` 步骤（省时）。若 payload 报缺 firmware 产物再补。
两个实测坑：① `PATH` 里若把 `env-llvm15` 放最前，`build-sheng-ufs-dagu.py` 会拿到 LLVM 15 的
`llvm-objcopy`，报 `option is not supported for MachO`；② 不给 `--out` 时 `out_root` 默认是
`UniXNU/out`（`config.py:117`），与既有产物目录不一致。

### A5 产物与校验（全部要通过才刷机）

| 检查 | 命令 / 位置 | 期望 |
|---|---|---|
| 配置生效 | `grep -c "CONFIG_XNU_OWNER_CACHE_MOUNT=y" out/dagu/ipados-17.7.11-21H461/dagu/.config` | 1 |
| 宏真的进了内核 | `nm -m out/.../dagu/kernel/kernel.macho \| grep -c native_owner_cache_stage` | ≥1（改前 0） |
| 补丁已应用 | `out/.../dagu/xnu-patches.list` 含 `dagu-owner-cache-report.patch` | 是 |
| 产物同批 | `boot/boot.json` 的 kernel_sha256 与 `kernel/kernel.macho` 的 payload 记录一致 | 一致 |
| 记录 | 记下 `kernel.macho` / `payload.img` / `boot/boot.img` 的 sha256 | 写入提交信息 |

### A6 刷机与取日志（Windows）

1. Mac `scp out/.../dagu/boot/boot.img` → Windows `shared-folder/`；
2. Windows：先确认回滚镜像在手，`fastboot flash boot <img>` → `fastboot reboot`；
3. 等设备停在用户态/panic 后，用现有工具导出 `bootlog/<tag>/{header.txt,msgbuf.txt,log.bin}`；
4. 把 `msgbuf.txt` 交回本会话分析。

### A7 判定表（按 `dagu: owner cache failed err=… stage=…` 判）

| 现象 | 含义 | 下一步 |
|---|---|---|
| 无 `owner cache failed`，且日志出现 `/` 上的 `mount-complete`、`handle_get_dev_by_role` 消失、libSystem 错误消失 | 成功 | 记录证据 → 进 M2 |
| `stage=0 err=80` | 根卷不满足「只读 + 设备存在 + 钩子授权」 | 看 `owner root ro=/decision=/autherr=`：ro=0 → 根被以读写挂载（需查 APFS mountroot 行为）；decision=0 → 钩子不认 UFS（转 A8 备选） |
| `stage=1 err=80` | `native_verified_block_volume_device` 找不到唯一 SystemOS 卷或未授权 | 查该卷是否发布（`NativeUfs: SystemOS volume … ready`）、UUID 是否 8846FE78、是否有第二个同 UUID IOMedia |
| `stage=3 err≠0` | `mount("apfs", "/", MNT_UNION|MNT_RDONLY)` 失败 | errno 查 APFS 侧原因（权限/只读/union 支持） |
| `stage=4/5` | 挂上但 union 结构或只读性校验失败 | 看 `mount=%d` 与 APFS 返回的 `MNT_UNION` 语义 |
| 启动即 `panic: rootvp not authenticated after mounting` | 根卷 root hash 路径与 owner trust 冲突 | 复核 `XNU_OWNER_ROOT_TRUST/AUDIT` 与 root 只读状态 |
| 出现 `EPERM`（shared cache 映射被拒） | 缺 carrier 授权 | 追加 `CONFIG_XNU_OWNER_CACHE_CARRIER=y` 重试 |

### A8 备选（仅在 A7 判定钩子不认 UFS 时启用）

在设备仓库 `package/` 新增 UFS 版三个钩子（`native_verified_block_root_authorized`、
`_volume_device`、`_manifest_sha384`），参考官方 `NativeVirtioBlock.cpp:317-370`，
放行条件用新增 boot-arg `native-ufs-allow-unverified=1`；同时把
`CONFIG_XNU_NATIVE_VIRTIO_BLOCK`/`…_ARCHIVE` 关掉，避免同一 `.o` 里的重复符号。
**这条路要走，才动驱动；按现有证据大概率不需要。**

### A9 回滚

保留刷机前的 `boot.img`（记录 sha256）；失败即 `fastboot flash boot` 回滚，不改分区几何。

## 4. 任务 B：panic 正文/栈落进 bootlog（已实现，待设备验证）

### B0 根因（不是「少一次 flush」）

- `boot_log_panic_flush()` 挂在 `panic_trap_to_debugger()` **首行**（`osfmk/kern/debug.c:1137`），
  此刻 panic 正文还没打印；
- 正文经 `consdebug_putc*()` → `debug_putc()` 写入 `debug_buf`，但 `debug_putc()` 只在
  `debug_buf_size != 0` 时生效；`gPanicBase == 0`（dts 无 `pram`、ADT 无
  `/chosen/embedded-panic-log-size`）时 `debug_log_init()` 早退，`debug_buf_size` 恒为 0，
  所有 panic 字符被丢弃；
- `conslog_putc()` 在 debugger 期间还早退（`osfmk/kern/printf.c:854-861`），msgbuf 同样拿不到；
- 附带发现：`SavePanicInfo()` 开头是 `while (!panic_info …) ;`，本板 `panic_info == NULL`
  → panic 打印完就**永久挂死**（这才是「panic 后必须长按电源」的真正原因）。

### B1 已实现方案（不依赖 iBoot panic 区）

1. `osfmk/kern/debug.c`：`debug_log_init()` 在 `!gPanicBase` 时把 `debug_buf_base/ptr/size`
   指向一块 64 KiB 内核静态缓冲（`dagu_panic_capture`），panic 字符通道恢复；
2. `osfmk/arm/model_dep.c`：
   - `paniclog_flush()` 在 `!gPanicBase` 时直接返回（否则会拿 0 当基址算长度）；
   - `SavePanicInfo()` 在 `!gPanicBase` 时跳过 `while (!panic_info …)` 死循环，改为
     「打印帧指针回溯 `dagu_panic_backtrace()`（≤24 帧，走 `paniclog_append_noflush`，
     因而同时进控制台与 `debug_buf`）→ 调弱符号 `boot_log_panic_flush_text(2)` 落盘 →
     `PEHaltRestart()` 重启」；
3. `package/BootLog.cpp`：新增 `boot_log_panic_flush_text(phase)`——把 msgbuf +
   `debug_buf` 文本（保留最新 16 KiB）+ marker 写进 msg 区，header 置 `state=6`、
   `slots_written=phase`；同时修掉 `rounds` 恒为 0 的 bug（改用 `live->rounds`）；
4. 新补丁 `patches/xnu/dagu-panic-capture.patch`，登记在 device series 的
   `dagu-bootlog-panic-flush.patch` 之前。

### B2 遗留（后续再做）

- 真 pram 方案（dts 加 `pram` + `/chosen/embedded-panic-log-size`）能拿到 Apple 的完整
  paniclog/stackshot，但要求一段可靠的保留内存，风险高于本轮收益；
- panic 字符双打（`NAATTIIVVEE`）是 `dagu-kprintf-release.patch` 强制串口输出导致同一字符
  经 `console_write_char` 与 `PE_kputc` 各画一次，纯观感问题。

### B3 验证（本轮）

刷 `boot-panic-20261118.img`（kernel `4ac22f0f…`、payload `33e22ddc…`、boot `a3ba2732…`）后：

| 检查 | 期望 |
|---|---|
| `msgbuf.txt` | 出现 `panic(cpu 0 caller 0x…): "NATIVE_UFS media report: …"` + disk 明细 + `[dagu] backtrace fp=… lr=…` + 若干 `[dagu]   #NN ret=…` |
| marker | `[boot_log] panic text (N bytes):` 与 `[boot_log] panic flush: phase 2, round N` |
| `header.txt` | `state=6`、`msg_bytes` 远大于 24643、`rounds>0`、`slots_written=2` |
| 设备行为 | panic 后**自动重启**，不再需要长按电源 |

## 5. 后续里程碑

- **M2 Data 卷**：`CONFIG_XNU_OWNER_DATA_MOUNT=y` + `CONFIG_XNU_NATIVE_RAM_BLOCK=y`，
  seed 用现成 `.cache/firmware/data-21H461.dbr`（`packed_data_ramdisk=true` 已就位），
  目标是 `/private/var` 可写、`tzinit/fsck` 不再因 EROFS 失败。
- **M3 服务推进**：修 swap（`Failed to open swap file 30`）、jetsam 压力、watchdog；
  之后才是 UI/GPU。

## 6. 风险与红线

- 只在 `UniXNU-dagu/` 改（defconfig、board.toml、新设备补丁）；`UniXNU/` 零修改。
- 不 push；本地 commit 前先报告。
- 打开这组宏后**钩子失败是硬 panic**，所以 A3 诊断补丁不是可选项。
- 刷机前备份 boot；记录每次产物 sha256，便于回滚与比对。
- 任何「让构建过」的手改 `out/`、`tree/` 行为一律禁止。

## 7. 待确认

1. 是否按 A0→A1→A2→A3→A4→A5 直接实施？
2. 任务 B 先做 B-min（字符环）还是直接 B-full（pram）？建议 B-min，B-full 放到 M2 之后。

## 8. 变更记录

- 2026-11-18 初稿（基于 5 名取证 agent + 1 名对抗复核的结论；证据索引见
  `docs/TEAM-2026-11-18-OWNER-CACHE.md` 与 `build/analysis-2026-11-18/*.md`）。
- 2026-11-18 03:1x：任务 B 按 B1 实现并构建通过（kernel `4ac22f0f…`、payload `33e22ddc…`、
  boot `a3ba2732…`，169,930,752 B），待设备验证；A4 补 `--out` 与工具链 PATH 顺序两个实测坑。

## 附录：证据索引（按主题）

| 主题 | 位置 |
|---|---|
| owner cache 主实现 | `bsd/kern/kern_exec.c:7019-7180`（`native_owner_cache_prepare`）、`:8189-8192` |
| boot manifest | `UniXNU/patches/xnu/offline-owner-boot-manifest.patch`（`IOKitBSDInit.cpp` 内实现） |
| union 门槛 | `kern_exec.c:7060-7061 #error`；`config/MASTER:147` `-DCONFIG_UNION_MOUNTS` |
| development 门槛 | `kern_exec.c:7020-7021 #error`；`config/MASTER:645` `-D DEVELOPMENT` |
| dyld_flags | `kern_exec.c:7166-7170`；`commpage.c:966-972`；`kern_sysctl.c:2146` |
| cache 搜索路径 | `vm_unix.c:420-425`；`kern_exec.c:7490-7494`（`/System/Cryptexes/OS` 链到 `/private/preboot/Cryptexes/OS`） |
| 钩子实现与桥接 | `UniXNU/drivers/VirtioMmioBlock/NativeVirtioBlock.cpp:35-44, 240-320, 317-370`；`UniXNU-dagu/drivers/ShengUfs/NativeUfs.cpp:2359-2417` |
| 配置→宏映射 | `UniXNU/scripts/unixnu/config.py:82-109`、`kernel.py:17-27`、`scripts/build-xnu-4k-baseline.sh:148,393-545` |
| panic 打印路径 | `osfmk/kern/debug.c:1137,1367-1400,1777-1786`；`osfmk/kern/printf.c:854-861` |
| 自伤 panic | `UniXNU-dagu/drivers/ShengUfs/NativeUfs.cpp:2794-2811, 3015-3022`；`board.toml:109` |

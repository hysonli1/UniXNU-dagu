# 补丁索引（`patches/`）

> 最后更新：2026-12-17。共 **18 个补丁文件**：**10 个**走 `xnu/series`（device 层）生效、
> **5 个**由显示组件脚本内应用、**2 个**由 GPU 插件/转换器构建脚本应用、**1 个** `scripts/`
> 仓级构建脚本补丁（由 `scripts/dagu/dagu.mk` → `dagu-cc.py apply-patches` 幂等应用）。
> 另有 4 条外部补丁经 series 的 `component:` / `arch:` 前缀引用，文件不在本目录。
> 命名统一为 `dagu-<模块>-<作用>.patch`：`build-`（构建输入）、`display-`（显示组件）、
> `ufs-`（存储）、`gpu-`、`log-`（日志/panic）、`syshook-`（挂载钩子）、`single-apfs-` /
> `staged-apps-`（单容器与预装应用）、`premodload-`（内核锁序），以及诊断类
> `procdiag-` / `filecat-`。

## 一、总览

| 分组 | 文件 | 行数 | 应用方式 | 状态 |
|---|---|---|---|---|
| **XNU 设备层（10）** | `xnu/dagu-build-driverkit-headers.patch` | 6200 | `xnu/series` | 生效 |
| | `xnu/dagu-display-video-physical.patch` | 83 | `xnu/series` | 生效 |
| | `xnu/dagu-log-kprintf-panic.patch` | 471 | `xnu/series` | 生效 |
| | `xnu/dagu-board-bsd-init.patch` | 35（+6） | `xnu/series` | 生效 |
| | `xnu/dagu-syshook-mount.patch` | 134 | `xnu/series` | 生效 |
| | `xnu/usb-console/dagu-procdiag-export.patch` | 454 | `xnu/series` | 生效 |
| | `xnu/usb-console/dagu-filecat-export.patch` | 109 | `xnu/series` | 生效 |
| | `xnu/dagu-premodload-lock-order.patch` | 158 | `xnu/series` | 生效 |
| | `xnu/dagu-single-apfs-mount.patch` | 277 | `xnu/series` | 生效 |
| | `xnu/dagu-staged-apps-mount.patch` | 278 | `xnu/series` | 生效 |
| **显示组件（5）** | `dagu-display-frameinfo.patch` | 19 | `scripts/dagu/dagu-gop-display.py:135` 的 `BOARD_PATCHES` | 生效 |
| | `dagu-display-softguard.patch` | 40 | 同上 | 生效 |
| | `dagu-display-writecombine.patch` | 28 | 同上 | 生效 |
| | `dagu-display-vsync60.patch` | 102 | 同上 | 生效 |
| | `dagu-display-scanout-kona.patch` | 76 | 同上 | 生效 |
| **GPU（Metal 前端/转换器，2）** | `dagu-gpu-metal-frontend-ios17-xr10.patch` | 68 | `scripts/dagu/userland/dagu-gpu-metal-plugin-variant.py:55`，打到 staging 的 `NativeBridgeMetalFrontend.mm` | 生效 |
| | `dagu-gpu-metal2vulkan-floor-a6xx.patch` | 38 | `scripts/dagu/userland/dagu-gpu-metal-bridge-variant.py:36`，打到 staging 的 translator 树 | 生效 |
| **仓级构建脚本（1）** | `scripts/dagu-ufs-archive-path.patch` | 11 | `scripts/dagu/dagu.mk:123` → `dagu-cc.py apply-patches` | 生效 |

`xnu/series` 共 14 条生效行 = 上表 10 个本地文件 + 4 条外部条目：
`component:XnuPrelink/patches/*.patch` 两条（`UniXNU/kits/XnuPrelink/patches/`，预链接组件自带）、
`arch:../../../patches/xnu/sheng-platform-power.patch`、`arch:.../zzz-boot-progress.patch`（官方 arch 层）。

**soc 层补丁不在本目录也不在 series 里**：`UniXNU-sm8250-common` 的
`patches/xnu/series`（`native-smp-secondary.patch`、`native-smp-type-clusters.patch`）由 feed
自动应用，无需登记。

## 二、应用方式

### 1. 走 `xnu/series`（device 层，主要方式）

分层顺序由 `board.toml` 的 `kernel.patch_series` 决定，固定 **arch → soc → os → device**
（解析代码 `UniXNU/scripts/unixnu/patches.py:14-33`）。本板在
`board.toml:160-165`（`[os_overrides."ipados-17.7.11-21H461".kernel]`）用 profile 级
`patch_series` 覆盖去掉了 os 层（官方 os series 带 `zzz-boot-progress`，会与 device 层重复，
且应用次序错会失败在 `bsd/kern/bsd_init.c` hunk 4），所以 arch 层两条必须在这里显式重列。
series 行写法：

```
dagu-xxx.patch                       相对 patches/xnu/
usb-console/dagu-xxx.patch           子目录（按子系统分组；当前 usb-console/ 两条）
arch:../../../patches/xnu/zzz.patch  跳到 arch 层
component:XnuPrelink/patches/*.patch 跳到组件目录
# 开头                               注释，跳过
```

### 2. 由显示组件脚本内应用

`scripts/dagu/dagu-gop-display.py:135` 的 `BOARD_PATCHES` 把五个显示补丁按顺序打到**组件副本**
（`apply_board_patches()`，`scripts/dagu/dagu-gop-display.py:709`）上，不碰官方
`tree/drivers/GopFramebuffer`。这类补丁**不进 series**。

### 3. 由 GPU 构建脚本内应用

两个 Metal 补丁都不进 series，也不碰 `UniXNU/` 源码，只打到本仓 `build/` 下的 staging 副本。
脚本 2026-12-17 起位于 `scripts/dagu/userland/`（手工触发的用户态/GPU 构建器）：

- `scripts/dagu/userland/dagu-gpu-metal-plugin-variant.py:55` 取 `patches/dagu-gpu-metal-frontend-ios17-xr10.patch`，
  用 `git apply -p<strip>` 打到 `build/dagu-plugin/NativeBridgeMetalFrontend.mm`
  （`…:158-161`，打前先 `--reverse --check` 判是否已打）；
- `scripts/dagu/userland/dagu-gpu-metal-bridge-variant.py:36` 取 `patches/dagu-gpu-metal2vulkan-floor-a6xx.patch`，
  打到 `build/dagu-bridge/src`（`…:56-59`，同样先反向 check 再 apply）。

### 4. 由 `dagu.mk` / `dagu-cc.py` 应用到 xnu 工作副本（`scripts/` 组）

`patches/scripts/dagu-ufs-archive-path.patch` 改的是官方 xnu 源码树里的
`scripts/build-xnu-4k-baseline.sh`，所以它既不是内核补丁也不进 series：

- `scripts/dagu/dagu.mk:123` 在内核模块构建前调
  `$(DAGU_CC) --device "$(DEVICE)" apply-patches --tree "$(TREE)"`；
- `scripts/dagu/dagu-cc.py:526-548`（`cmd_apply_patches`）迭代 `patches/scripts/*.patch`，
  先 `git apply --check -R`（反向能打 = 已打过，跳过）再 `git apply`，天然幂等；
- `dagu-cc.py:588-606` 自测覆盖「应用一次 → 结果含 `XNU_NATIVE_UFS_ARCHIVE` → 再跑一次 no-op」；
- `scripts/dagu/check-modules.py:370-375` 交叉校验：`CONFIG_XNU_NATIVE_UFS_ARCHIVE` 非空时该补丁必须存在。

## 三、每个补丁做什么

| 补丁 | 作用 |
|---|---|
| `dagu-build-driverkit-headers.patch` | 生成新版 xnu 缺的 DriverKit / TrustCache 头文件。`prepare-xnu-source.py` 原本从 `raw.githubusercontent.com` 取，本机不可达；它的 restore 会跳过已存在文件，所以本补丁让每次内核构建离线可复现 |
| `dagu-display-video-physical.patch` | **两件事（与日志补丁联动的成对修改，83 行）**：① `initialize_screen()` 强制 `makeMapping = TRUE`——固件交出的帧缓冲基址不带物理位标记，原逻辑会把物理地址当虚拟地址解引用；② **本文件拥有 `dagu_video_console_active` 符号定义**（`video_console.c`），`vcputc_options()` 热路径从“每个字符都 `PE_parse_boot_argn` 扫一遍 boot 命令行”降为一条 relaxed 原子读；写者是 `pe_kprintf.c:STARTUP(TUNABLES)` 与 `DaguDisplayGlue.cpp`（首帧桌面释放控制台时清零）。serial 与 msgbuf 输出不受此开关影响。与 `dagu-log-kprintf-panic.patch` 强绑定：后者 gate 的就是这个符号，所以本补丁必须排在它**之前** |
| `dagu-log-kprintf-panic.patch` | **两部分（2026-12-06 合并 64 + 315 行；2026-12-07 随 `DebugUtil v2` 重写为 471 行）**。**Part 1 打开输出并接管单一开关**：`PE_init_kprintf_config()`（`STARTUP(TUNABLES)`）现在只解析一次 `dagu-video-console`（缺省 1），同时决定 `disable_serial_output`、`disable_kprintf_output` 与 `dagu_video_console_active`；`kprintf()` 在此之上再 gate 一次同一符号——`=0` 时内核与 Apple kext 全部回落原生 `os_log_with_args()`（不关中断、不 spin `kprintf_lock`、不做被丢弃的格式化）；`vc_initialize()` 改调 `gc_enable(TRUE)`（`gc_enable(FALSE)` 会清空 `gc_buffer_size`，字号环为空时 `gc_scroll_up` 直接返回，画面只会不断覆盖最后一行）；`bsd_init.c` `DEBUG_BSDINIT` 置 1。**Part 2 panic 落盘**：`debug_log_init()` 在无 DT pram 区时用 64 KiB 内核缓冲接管 panic 文本；`dagu_logf` + 有界栈回溯写进 `debug_buf`（不碰控制台，init 交接后写控制台会挂总线）；`panic_trap_to_debugger`(phase 2)、`DebuggerWithContext`(2)、`SavePanicInfo`(3)、`halt_all_cpus`→`dagu_halt_flush`(4) 交到 UFS 日志窗；另修 `ext_paniclog` 里 `panic_info`/`gPanicBase` 为 NULL 的 Data Abort（否则 `is_debug_ptr_in_ext_paniclog` 空指针跳转）。涉及 `bsd/kern/bsd_init.c`、`osfmk/arm/model_dep.c`、`osfmk/arm64/machine_routines.c`、`osfmk/console/video_console.c`、`osfmk/kern/debug.c`、`osfmk/kern/ext_paniclog.c`、`pexpert/arm/pe_kprintf.c` |
| `dagu-board-bsd-init.patch` | **唯一的板级早启钩子（6 行新增，只动 `bsd/kern/bsd_init.c`）**：`vfsinit()` 之后弱符号调用 `dagu_board_init_run_bsd()`，由 `package/core/Board/DaguBoardInit.cpp` 的注册表按序执行 `L0 hwmon -> L1 apps_smmu_adopt -> L2 ufs_storage -> L3 gpu_bringup -> L3 video`（`package/core/Common/init/DaguInitTable`，`macho_gate` 保证 0 静态构造器）。2026-12-17 由三条旧补丁收口而来：`dagu-ufs-storage-runtime`（14 行，`native_source_storage_start`，现役实现在 `package/drivers/UfsDisk/iokit/UfsBootstrap.cpp:232`，让手工注册的存储类在 root wait 之前就位）、`dagu-gpu-bringup-register`（17 行，`dagu_platform_late_init`，把 GPU bring-up 服务注册进 IOKit，`IOResources` 匹配后由自己的 `start()` 跑，见 `package/drivers/Adreno650/ARCHITECTURE.md` §11.1）、`dagu-video-register`（15 行，`dagu_video_module_init`，Video 独立模块、自门控 `dagu-video` 缺省 0，`dagu-video=1` 时 PAS 9 / HFI bring-up 在 `bsd_init` 线程同步完成）。三者全部 `weak_import` + `DAGU_INIT_FLAG_OPTIONAL`，缺任一 archive 内核照常启动；**新增早启驱动只改 `DaguBoardInit` 清单，不再改 XNU** |
| `dagu-syshook-mount.patch` | **SysHook Phase 1 的唯一内核薄钩子（134 行，只动 `kern_exec.c`，+116）**。把原来的 4 条 `dagu-*-mount.patch`（audio HAL / lockdown pair-trust / Bluetooth userland / Wi-Fi supplicant+launchd cache，连同 10 个裸全局 `dagu_*_{stage,status}`）收口成一条固定钩子，落点仍是 `native_gpu_addon_prepare()` 内、上游 wallpaper 叠挂之后、`native_cryptex_os_view()` 之前。补丁体只做纯胶水：① 导出 `dagu_syshook_kernel_ops_t`，与 `package/core/SysHook/SysHook.h` 的 `SysHookKernelOps` **逐字节同布局**（`union_mount` / `read_file` / `boot_arg_u32` / `boot_arg_str` / `log_line`）；② `syshook_kern_union_mount` 直接转调既有 `native_gpu_addon_mount(p, scratch, 0x600, …)`，复用 `native_bindfs_boot_mount` / `BINDM_FORCE_ROOT`，source∈[2,0x100]、point∈[2,0xE0] 边界防御；③ `syshook_kern_read_file` 用 `vnode_open` / `vn_rdwr(UIO_READ, UIO_SYSSPACE)` / `vnode_close` 读 `/private/var/ngpu/hooks.manifest`（≤8191 B、NUL 结尾、单次 I/O）；④ `boot_arg_u32`/`boot_arg_str` 包装 `PE_parse_boot_argn`，`log_line` = `printf("%s\n")`；⑤ 弱调用 `dagu_syshook_mount_all(p, (uint64_t)scratch, &ops)`，未链接 `libSysHook.a` 时 `&func` 判空把整块折叠掉（镜像与 stock GPU addon 一致）。具体 hook 的源目录/挂载点/keeper/probe 全部由 `package/core/SysHook/` 在用户态按 manifest 编排；Phase 2 起新增用户态 Hook 不再改 XNU、不再重编内核。**仍在 `gpu-addon=1` 早退之后**，单条 hook 开关走 manifest 的 `boot_arg` 列 / `syshook-skip=<name>`（不再需要 `audio-addon`/`bt-addon`/`wifi-addon`）。自检：`nm -u bsd/kern/kern_exec.o` 应含 `_dagu_syshook_mount_all`，且不再出现 `_dagu_audio_hal_stage` / `_dagu_lockdown_pairtrust_*` / `_dagu_bt_*` / `_dagu_wifi_*` 等旧全局 |
| `usb-console/dagu-procdiag-export.patch` | **v32 建立、v33–v37 扩充的只读「内核缓冲」proc-info API（454 行，只动 `kern/proc_info.c`，+392；`DAGU_PROCDIAG_VERSION=5`）**。`proc_pidinfo()`/`proc_pidfdinfo()` 在本文件里是 `static`（`:148-149` 的 `static int __attribute__((noinline))` 原型，nm 里是小写 `s`）且只 `copyout` 到用户地址，内核内调用者用不了，控制台也不能依赖 `struct proc/socket/vnode` 布局——故在本文件内用现有 filler 填扁平标量结构：`dagu_proc_summary`（pid/ppid/status/nfiles ← `proc_pidbsdinfo`，thr + user/system ns ← `proc_pidtaskinfo` + `absolutetime_to_nanoseconds`）、`dagu_proc_fdlist`（← `proc_fdlist_internal`）、`dagu_proc_fd_vnode`（vnode 路径 ← `vnode_getwithvid` + `vn_getpath`）、`dagu_proc_fd_socket`（family/type/proto/state/qlen/incqlen/kind/lport/fport/so ← `fp_get_ftype` + `fill_socketinfo`，`so` 是 `VM_KERNEL_ADDRHASH(socket)`，用于跨进程比对 listener 是否被继承）、`dagu_proc_thread_state`（v35/v36：tid/pc/lr/sp/cpsr + `raw[34]` 272 B 原始状态块，最多 16 条，全程 Mach KPI：`task_lock` 在 `fill_taskthreadlist`、`thread_mtx` 在 `thread_get_state`，不停止/唤醒线程，取不到的跳过）、`dagu_read_user`（v37：≤4096 B 进程用户内存切片，`get_task_map` + `vm_map_read_user`，未映射返回 `KERN_INVALID_ADDRESS`→`EFAULT`，绝不 panic）。全部只读：`proc_find/proc_rele`、`proc_fdlist_internal` 的 fd 锁、`fp_get_ftype` 的 I/O 引用（`fp_drop` 与 `proc_pidfdinfo` 一致）、`vnode_getwithvid/vnode_put` 与 `pid_vnodeinfopath` 同法、`fill_socketinfo` 的 socket 锁；不写任何内核对象、不跨全程持锁。消费方：`package/drivers/Usb/DaguUsbCdc.cpp`（`usb.ps` / `usb.fd` / `usb.thr [raw]` / `usb.mem`） |
| `usb-console/dagu-filecat-export.patch` | **v34 只读内核文件读取口 `usb.cat`（109 行，只动 `vfs/vfs_syscalls.c`，+77）**。控制台是内核线程、没有自己的 fd，而定位 lockdownd 卡点要读它自己的 `/private/var/logs/lockdownd.log`（以及 os_log / crash report）。`dagu_cat(path, buf, buflen, *outlen, *filesize, offset)`：打开 = `FREAD\|O_NOFOLLOW`（无 `O_CREAT`/`FWRITE`/截断，不改 mode、不碰时间戳）；关闭 = `vnode_close(vp, FREAD, ctx)`；唯一 I/O = `vn_rdwr(UIO_READ, …, UIO_SYSSPACE)` 读进调用方内核缓冲（无 copyout、无用户地址、无 `UIO_WRITE`），调用 idiom 与 `kern_exec.c` 里已有的 `native_gpu_addon_equal` 一致（本树 `vn_rdwr` 签名是 `(cred, int *resid, proc_t)`）。`buflen` 上限 `DAGU_CAT_MAX=8192`（内核与驱动两侧都 clamp），每次调用只做一次 `vn_rdwr`，大文件由控制台按 `offset` 分段读，不在持 vnode 锁时循环。返回 0 时 `*outlen`=实读字节、`*filesize`=整文件长度；失败返回 vnode 调用的 errno 并把两者清 0 |
| `dagu-premodload-lock-order.patch` | **原生 kext 加载与自注册 OSMetaClass 的 AB-BA 死锁修复（158 行，+58/-1，动 `libkern/c++/{OSKext,OSMetaClass,OSRuntime}.cpp`）**。移植自 `UniXNU/patches/xnu-12377/native-modload-lock-order.patch`（上游为同一死锁写的官方补丁，注释原文即 “sheng macOS run24 and run27: no IOMedia finished matching, root never appeared”），命名与实现照抄上游（`OSKextLockForModLoad` / `OSKextUnlockForModLoad` / `native_modload_kext_waits`）。根因：XNU 加载任何原生 kext 走 `OSKext::load` → `OSRuntimeInitializeCPP` 时已持递归锁 `sKextLock`，`preModLoad` 再取 `sStalledClassesLock`（顺序 `sKextLock → sStalledClassesLock`，`OSKext.cpp:6086 → 8446`、`OSMetaClass.cpp:782`）；而 kext load 之外自行注册类的调用者顺序相反（`preModLoad` 全程持 `sStalledClassesLock`，`postModLoad` 里 `lookupKextWithIdentifier` 再取 `sKextLock`，`OSMetaClass.cpp:859 → OSKext.cpp:4257`）。dagu 自注册 `OSMetaClass` 的驱动（KeyStore/Backlight/Touch/SensorHid/Display/AGXAccelerator/NativeUfs）正是后一类，故 AB-BA 对本板是**通用**死锁，与具体 kext 无关（v103 摘掉早期 IOGPUFamily 后死锁点无缝转移到纯苹果 `…AppleFSCompressionTypeZlib calling module start function`）。修法：`preModLoad` 先取 `sKextLock`（递归锁）再取 `sStalledClassesLock`，`postModLoad` 严格逆序释放。加固两点：**D1** `postModLoad` 只在 `loadHandle == sStalled` 时消费解锁标志，非法/过期句柄直接 `kOSMetaClassInternal` 返回，避免在未持锁线程上 `IORecursiveLockUnlock`（`IOLocks.cpp:238` `assert(lock->thread == IOThreadSelf())`）；**D2** `OSRuntime::OSRuntimeFinalizeCPP` 跳过 `postModLoad(NULL)`（`preModLoad` 的 `kalloc_type_tag` 失败路径会返回 NULL，并已在此补上它漏放的两把锁），否则会去放一把没持有的锁并 `kfree` 别人的 `sStalled`。判读：`native_modload_kext_waits` 非 0 且日志出现 `OSKext: class registration waited for a kext load (<n>)` = 补丁生效且当时确有 load 在飞；挂死而无此行则卡点在 `preModLoad` 之上 |
| `dagu-single-apfs-mount.patch` | **单 47 GiB APFS 动态容器的全部内核侧接线（277 行，+182/-4，动 `bsd_init.c` + `kern_exec.c` + `IOKitBSDInit.cpp`）**，全程由 `-DXNU_DAGU_SINGLE_APFS=1` 门控（`CONFIG_XNU_DAGU_SINGLE_APFS=y` 经 `CONFIG_XNU_EXTRA_CFLAGS` 变成全局 `-D`）；关掉该宏 = 逐字节回到旧三盘行为，每条 hunk 都落在 `#if/#else` 里。① `bsd_init.c`（`require_rootauth`）：单容器没有 owner 签名镜像集可校验，改用 `native_ufs_single_disk_root_authorized(dev_t)`（`package/drivers/UfsDisk/iokit/UfsVolumeLookup.cpp`：“这个 `dev_t` 的 provider 链是否落在我们发布的 `UfsWholeDiskDevice` 上”），读到只读根卷即 `owner_authorized = 1`，随后立刻 `native_ufs_publish_single_boot_manifest()`，失败直接 `panic("single-apfs boot-manifest publish failed")`（launchd 没有 `/chosen/boot-manifest-hash` 就起不来，与其把同一失败推迟到 pid 1）。② `IOKitBSDInit.cpp`：该 publish 用固定域 `UfsDisk.SingleApfsBootSet.v1` + 根卷 UUID `04769D26-2CA0-4825-B443-E2E5F88300F2` 算 48 字节 SHA-384，在 `/chosen` 尚无 hash 时写入 `owner-boot-manifest-domain` + `boot-manifest-hash`，并用 `IOGetBootManifestHash` 回读校验（不一致整组回滚）；已有固件/苹果写的 hash 时一律保留、只回读记录。③ `kern_exec.c` `native_owner_cache_prepare()`：SystemOS 已离线合入根卷、`Cryptexes/OS/{System,usr}` 就是同卷软链，整段 `MNT_UNION` + bindfs 不再编译（`#else` 保留旧实现），置 `dyld_flags \|= 8` 并调 `commpage_update_dyld_flags` 关闭 Cryptex1 libignition 等待后，以 `*envp = USER_ADDR_NULL` / stage=6 / status=0 返回；这也去掉了本函数对 `native_verified_block_root_authorized` / `native_verified_block_volume_device` 的引用，正是 `CONFIG_XNU_VERIFIED_ROOT_PROBE=n`（不链接 `libVerifiedRootProbe.a`）能成立的前提。④ `native_cryptex_os_view()`：跳过 3 次 `native_cryptex_os_bind`（bindfs 会把真实的 `/System`、`/usr` 用空目录盖住），直接 `vnode_lookup` `…/WebContentExtension.appex/Info.plist`，命中即 stage=5。⑤ `native_owner_data_prepare()`：不再调 `native_ram_block_volume_seed`，改调 `native_ufs_volume_device(XNU_OWNER_DATA_VOLUME_UUID, …)` 拿同容器 `disk0s1s2` 的 `device_path`/`dev_t`/`Size`（校验 `device != NODEV` 且 `size >= 1 MiB`），随后完全复用 0x150 字节 `mount("apfs","/private/var",0,…)` payload、挂载后 `actual == device && !readonly` 校验与 `native_gpu_addon_prepare(p, scratch)`，所以 GPU addon / `SysHook` / 暂存 App 拷贝 100% 照常。UUID 为 `"AUTO"`（镜像在编译之后生成，Data 卷 UUID 不是编译期常量）时，`UfsVolumeLookup.cpp` 按「名为 `Data`、是 leaf、UUID ≠ 根卷、BSD 身份完整、且全 registry 唯一」选卷；boot-arg `ufsdisk-data-uuid=<UUID>` 可覆盖为精确 UUID 而不必重编内核。构建自检：`nm kernel.macho` 必须有 `_native_ufs_single_disk_root_authorized` / `_native_ufs_publish_single_boot_manifest` / `_UfsWholeDiskDevice` 相关符号；关掉宏时三个 `.o` 与打补丁前逐字节等价（`git apply --reverse --check` 可验） |
| `dagu-staged-apps-mount.patch` | **预装系统应用只读联合叠挂（278 行，只动 `kern_exec.c`，+242）**，由 boot-arg `owner-staged-apps` 门控（`=1` 叠挂 + 每次开机刷新 MiI/LS 缓存并保留健康桌面布局，`=2` 额外强制重置桌面布局；缺省/`=0` 不动作）。① 在 `native_owner_data_prepare()` 完成 `/private/var` 挂载与 `native_staged_apps_prepare()` 之后，复用 `native_gpu_addon_mount(MNT_RDONLY\|MNT_UNION, BINDM_FORCE_ROOT)` 把 `/private/var/staged_system_apps` 叠挂到 `/Applications`（keeper `Preferences.app/Info.plist`、probe `Files.app/Info.plist`；stage=5/status=0 表示双层均可见）。因 29 个可卸载系统应用均带 Apple 原厂签名、CDHash 100% 命中 Static Trust Cache，无需重刷 47 GiB UFS 镜像、无需 AppSync 即可补齐「跳过 Setup Assistant（`com.apple.migration.plist` 抑制 `SystemAppMigrator`）」导致的桌面应用缺失。② **每次开机**（stage==5 且 status==0 后）固定删除 MobileInstallation / LaunchServices 重建触发文件：`LastBuildInfo.plist`、`LastLaunchServicesMap.plist`，并用 `native_staged_apps_drop_ls_root()` 在 **3 个**容器根下扫删 `com.apple.LaunchServices-*`（`mobile/Containers/Data/InternalDaemon`、`containers/Data/System`、`containers/Shared/SystemGroup`）。根因：`/Applications` 上的 `bindfs`（`bind_vfsops.c:226,412`）清掉 `PERSISTENTOBJECTIDS`、无持久化卷 UUID，每次开机重新 `vfs_getnewfsid`；`LastBuildInfo.plist` 存在时 `installd` 不重扫，`lsd` 复用旧 `.csstore` 会丢弃全部 29 个叠挂应用（`InstallationProxyService` 只剩 158 个下层应用）。③ **保留健康桌面布局**：`IconState.plist`（健康 ~4096 B，退化 1585–1888 B）用 `vnode_size()` 复核，仅当 `!marker_present \|\| enabled == 2 \|\| !icon_complete`（`vnode_size()==0 && icon_sz>=2500`）时才 unlink `IconState.plist` / `DesiredIconState.plist`；marker `/private/var/ngpu/staged-apps-ls-rebuilt-1` 缺失或 `=2` 时重写。每次开机打印 `[dagu] owner-staged-apps mounted (/Applications union): ls_removed=… icon_reset=… icon_state=… B marker_rc=…`（`icon_reset` 0 = 保留布局，1..2 = 重置布局；保留布局时 `marker_rc` 为 0）。两条 `vnode_lookup` 分支都 `vnode_put`，零引用泄漏 |
| `dagu-display-frameinfo.patch` | selector 74 的答案从 `count=0 + Unsupported` 改为 `count=1 + Success`（`e5.toml` findings R388-R390 证明后者才是桌面合成需要的；前者会让 UI 会话几帧后卡住）。附带前 8 次的 `DAGU-FRAMEINFO` 诊断打印 |
| `dagu-display-softguard.patch` | slot 211 / 306 两个软保护桩。调用方都丢弃返回值（反汇编确认），不填结构、不造 surface，只为让虚表遍历通过；同版本参考机 `e5` 也是这么做的（`e5.toml:592,596`） |
| `dagu-display-writecombine.patch` | 为 GOP 目标 framebuffer 映射启用 `gop-dst-wc=1` Write-Combine 映射 |
| `dagu-display-vsync60.patch` | 修复 `vsync=60` 落在 `hz > 60` / `hz <= 60` 门槛缝隙的问题：`registerService` 放宽至 `hz >= 60`、`getRefreshAttributes` 改为 `hz < 60`，并用 250 ms 低频 watch 兜底首帧前注册的客户端（v51 实机验收：`backboardd` 空闲 CPU `31.3% → 9.6%`，消除 `ll` 旋转 25s 卡死） |
| `dagu-display-scanout-kona.patch` | **M4-A2/A3 零拷贝直扫与 120 Hz 时序回读**。① MDP 换成 dagu 的 DPU 9.2 偏移：`kCtlFlush 0x15018 → 0x1018`（`0xae02018` = CTL0_FLUSH）、`kBootIova 0xb8000000 → 0x9c000000`（splash PA）、`kBootStride 0x2fa0 → 0x1900`（1600 px）；② `startDirect()` 在 `mode>=2` 但 `native_ufs_dpu_state` 未置 bit31 时打一行 `DAGU-DPU: startDirect skipped state=0x%x`，映射 `mdp` 后一次性只读回读 VIG0/VIG1、CTL0 与 `INTF1/INTF2`（`en`/`per`/`fc`，`0x6a800`/`0x6b000`）并打两行 `DAGU-DPU:` 日志；③ 自动适配右半屏拓扑：`vigAddrOff[1] = 3200`（按 `VIG1.addr == VIG0.addr + 3200 && VIG1.xy.x == 0` 判定）。与 vsync60 无重叠 hunk，**必须排在它之后**应用 |
| `dagu-gpu-metal-frontend-ios17-xr10.patch` | iPadOS 17 的 Adreno 650 Metal 前端：XR10 550..555 颜色附件在 render pipeline descriptor 里映射成 `MTLPixelFormatRGBA16Float`（metal2vulkan 拒 framebuffer-fetch 与 550..555 混合，也分配不了这类 target）；补 `newFunctionWithName:constantValues:pipelineLibrary:error:` SPI（忽略 pipeline library）；render server（`backboardd`）保持 `renderStderr=false`，否则重开 fd 2 触发 EXC_GUARD ns=25 code=0xdd；`gFirstProblem` 200→720 B、`GpuTraceProblem` 2→6 段，让完整拒绝文本进内核 GPU ring |
| `dagu-gpu-metal2vulkan-floor-a6xx.patch` | `storageBuffer8BitAccess` 从 REQUIRED 移到 OPTIONAL（Adreno 6xx 无 8-bit storage buffer，Turnip 在 a6xx 报 false；Metal 也没有。缺它时 runtime 用 word 组合取值，所有 profile 都允许），并删掉 `tests/floor.rs` 里对应的 REQUIRED 用例 |
| `scripts/dagu-ufs-archive-path.patch` | **仓库级构建脚本补丁（11 行，+1/-1，只动 xnu 源码树 `scripts/build-xnu-4k-baseline.sh`）**。把 `UFS_ARCHIVE=$ROOT/build/sheng-ufs/libShengUfs.a` 改成 `UFS_ARCHIVE=${XNU_NATIVE_UFS_ARCHIVE:-$ROOT/build/sheng-ufs/libShengUfs.a}`，让现役 `package/drivers/UfsDisk` 产出的 `libUfsDisk.a`（`{tree}/build/dagu/libUfsDisk.a`）能经 `CONFIG_XNU_NATIVE_UFS_ARCHIVE` 注入内核 `-Wl,-force_load`；未设变量时行为与上游一致。由 `dagu.mk` → `dagu-cc.py apply-patches` 幂等应用（见第二节第 4 条） |

## 四、顺序约束（改 series 前必读）

1. **`zzz-boot-progress` 必须在 `sheng-platform-power` 之后**：它插入后者新增的
   `#if XNU_SHENG_PMGR` 块，反过来应用会失败在 `bsd/kern/bsd_init.c` hunk 4（2026-11-15 实测）。
2. **同一个补丁不能出现在两层**，否则 `patches.py:32` 硬报错 `patch appears twice`。
3. `dagu-board-bsd-init` 独占 `bsd_init.c` 的 `vfsinit()` 邻域（原 `dagu-ufs-storage-runtime` /
   `dagu-gpu-bringup-register` / `dagu-video-register` 三条已合并，见第六节 2026-12-17）。
   它之后没有任何 series 补丁再动这一邻域；新增早启驱动请改 `DaguBoardInit` 清单，不要再插
   `bsd_init.c`（否则与弱钩子的执行次序会重新分裂成两套）。
4. 合并过的补丁内部结构已固定，不要再拆：`dagu-log-kprintf-panic` 的 `debug_buf` 初建（`debug_log_init`）
   先于所有写者，否则 `dagu_putc` 无处可写。另：`dagu-display-video-physical`（定义 `dagu_video_console_active`）
   必须在 `dagu-log-kprintf-panic`（gate 该符号）之前，否则后者注释里引用的符号无处解释；
   两者现为**成对修改**——改一个就要同步另一个与第三节的行数记录。
5. **`dagu-staged-apps-mount` 必须在 `dagu-single-apfs-mount` 之后**：它接在
   `native_owner_data_prepare()` 尾部、复用单容器挂出来的 `/private/var` 与
   `native_staged_apps_prepare()` 的结果。
   （原约束「`dagu-data-mount-wait` 先于 `dagu-single-apfs-mount`」随该补丁 2026-12-17 撤除而消失：
   `dagu-single-apfs-mount` 已重基，其 hunk 尾随上下文回到未打 wait 补丁时的原始 2 行
   `native_ram_block_volume_seed(...)`。）
6. **`dagu-syshook-mount` 在 `xnu/series` 里位于所有 `native_owner_data_prepare`
   邻域补丁之前**，只动 `native_gpu_addon_prepare()`；它导出的 `dagu_syshook_kernel_ops_t`
   布局与 `package/core/SysHook/SysHook.h` 强绑定，改任何一侧都要同步另一侧（补丁头已注明
   nm 自检命令）。
7. 两个诊断补丁（`procdiag-export` / `filecat-export`）
   **依赖 `dagu-log-kprintf-panic` 打开的 RELEASE kprintf 通道**：没有它 `printf`/`kprintf`
   走原生 `os_log_with_args()`，`log` 回放看不到这些行。它们互相之间无顺序依赖
   （打印限流计数都是文件内 `static`）。
8. 已删除的 `experimental/dagu-process-diagnostics.patch`（进程死亡/信号/trap 诊断）如需重查，
   从 git 历史取回；重启用前先确认它能干净打在当前树上（其 death-report 部分对应的
   `dagu-death-report.patch` 已于 2026-12-17 一并撤除，需要时同样从 git 历史恢复）。
9. **显示补丁顺序固定**为 `frameinfo → softguard → writecombine → vsync60 → scanout-kona`。
   `scanout-kona` 的 hunk 落在 `vsync60` 改过的 `startDirect()` 邻域与 `kVig/kCtlFlush` 常量行上，
   提前会错位；2026-12-10 已用 5 个补丁按序打到 `UniXNU/drivers/GopFramebuffer` 副本上验证：
   全部干净应用，且结果与语法检查通过的源码逐字节一致（`diff` 为空）。

## 五、常见操作

**新增一个设备补丁**
```bash
# 1. 在 XNU 工作副本里改（tree/.cache/xnu-work），导出
cd out/dagu/<os>/<config>/tree/.cache/xnu-work
git diff -- <改过的文件> > ../../../../../../patches/xnu/dagu-xxx.patch
# 2. 登记进 series（顺序按第四节约束）
# 3. 重建，核对 kernel.macho 哈希变化符合预期
```

**停用**：在 series 里给该行加 `#`，文件保留。

**合并多个补丁**：
1. 复制已打全的 `tree/.cache/xnu-work`；
2. 逆序反向应用要合并的那几个 → commit 成基线；
3. 正序重新应用 → `git diff` 就是合并结果；
4. **验证**：把合并补丁单独打在基线上，`diff -rq` 与原来的树比对，必须完全一致；
5. 替换 series 条目，删除原文件。

> 2026-11-21 用这个方法做过三次：9 个诊断合一（848 行）、
> panic capture + flush 合一（当时 157 行，现已扩到 315 行），每次都通过了逐字节等价验证。

## 六、历史

2026-11-21 整理：21 个文件 → 8 个。删除的是已结案的诊断补丁
（`sig-trace` / `ips-read` / `brk-regs` / `death-report` / `trap-*` 五连）、
纯打印补丁（`init-watch` / `owner-cache-report`）和不再应用的 `shengufs-dagu.patch`
（UFS 已收归 `package/drivers/UfsDisk`，旧 `NativeUfs` 驱动归档在 `package/_NO_USE/NativeUfs`）。

2026-12-06 复点：新增 `xnu/dagu-gpu-bringup-register.patch`（GPU 服务注册）、
`dagu-gpu-metal-frontend-ios17-xr10.patch`、`dagu-gpu-metal2vulkan-floor-a6xx.patch`（GPU A6 冲刺），
`dagu-panic-logging.patch` 从 157 行增至 315 行、`dagu-display-frameinfo.patch` 从 28 行变为 19 行。
同日清理①：删除停用的 `xnu/experimental/dagu-process-diagnostics.patch`（848 行，SpringBoard 结案后
零记录），`xnu/experimental/` 目录一并移除。所有删除都能从 git 历史取回。
同日清理②（命名统一 + 合并，11 → 9 个）：
- 统一为 `dagu-<模块>-<作用>.patch`：`dagu-metal-frontend-*` / `dagu-metal2vulkan-*` → `dagu-gpu-metal-*`；
  `dagu-driverkit-headers` → `dagu-build-driverkit-headers`；`dagu-video-physical` → `dagu-display-video-physical`；
  `dagu-source-storage-runtime` → `dagu-ufs-storage-runtime`。
- `dagu-kprintf-release.patch`（64）+ `dagu-panic-logging.patch`（315）合并为
  `dagu-log-kprintf-panic.patch`（387）。两者文件集合零重叠，合并后与「先后各打一次」逐字节等价：
  在 pristine `xnu-10063.141.1` 上分别顺序应用与直接应用合并补丁，`diff -r` 两棵树完全一致；
  且合并结果与现役 `tree/.cache/xnu-work` 的 7 个受影响文件逐一相同。

2026-12-07 复点（合并后首次大改，`DebugUtil v2` 联动）：
- `xnu/dagu-log-kprintf-panic.patch` **387 → 471 行**：`PE_init_kprintf_config()` 成为 `dagu-video-console`
  的唯一解析点，同时决定 `disable_serial_output` / `disable_kprintf_output` / `dagu_video_console_active`；
  `kprintf()` 额外 gate 同一符号；`vc_initialize()` 改 `gc_enable(TRUE)` 修字环被清空导致不滚屏。
- `xnu/dagu-display-video-physical.patch` **56 → 83 行**：从原“每个字符 latch 一次 boot-arg”的惰性判定，
  改为拥有 `dagu_video_console_active` 符号 + 热路径一条 relaxed 原子读。两个补丁现在**必须联动**：
  本补丁在下、日志补丁在上，日志补丁 gate 的正是本补丁定义的符号（`patches/xnu/series` 已固定顺序）。
- 其余条目行数不变：`dagu-display-frameinfo` 19、`dagu-display-softguard` 40、`dagu-display-writecombine` 28、
  `dagu-gpu-metal-frontend-ios17-xr10` 68、`dagu-gpu-metal2vulkan-floor-a6xx` 38、其余 xnu 层 6200/14/17。
- **已知漂移（未修，不在本次写入范围）**：`patches/xnu/series:38` 的注释仍写 `dagu-log-kprintf-panic.patch (387 行)`
  与旧的四道闸描述（含已不存在的 `vcputc_options`/`gc_enabled` 双条件）；实际为 471 行且已改为单一
  `dagu_video_console_active` 开关。下次改 series 时一并更新（本次任务禁止修改 `patches/xnu/*`）。

2026-12-10 M4-A2（零拷贝直扫，11 → 12 个）：
- 新增 `dagu-display-scanout-kona.patch`（73 行）：dagu 的 DPU 9.2 偏移（CTL0 在 `0x1000`，flush `0x1018`；
  splash `0x9c000000`；1600 px 行 `0x1900`）、`startDirect()` 的两行 `DAGU-DPU` 诊断（skip 原因 / 回读几何）、
  右半屏 `vigAddrOff` 自动适配。`BOARD_PATCHES` 现已 5 个，顺序固定（见第四节第 9 条）。
- 同批显示组件脚本的 `ADRENO_STUBS_SOURCE` 弱桩从“一律返回 false”改为“返回 true + 全 0”：
  显示驱动的 `gpuWrote()` 在 provider 返回 false 时会每 200 µs 轮询到 5 s swap 超时（每帧 5 秒死锁）；
  GPU 构建下列表中 `package/drivers/Adreno650/services/A650Publish.cpp` 的强符号（`native_adreno_fences`、
  `_fences_detail`、`_surface_fence`，读 `gFenceSeq`、不加锁不阻塞）覆盖弱桩。
- 验证：5 个补丁按序打到 `UniXNU/drivers/GopFramebuffer` 副本全部干净应用，结果与用内核编译 recipe 做
  `-fsyntax-only` 通过的源码逐字节一致。

2026-12-17 全量复点（12 → 23 个，补登漏记的 8 个 + 单记录入 `scripts/` 组）：
- **XNU 设备层补登 7 个**（`xnu/series` 里一直在生效、本索引此前未登记）：
  `dagu-syshook-mount`（134，SysHook Phase 1 薄钩子，取代原 4 条 `dagu-*-mount.patch`）、
  `dagu-lockdown-trace`（186）、`dagu-death-report`（48）、`dagu-procdiag-export`（454，`DAGU_PROCDIAG_VERSION=5`）、
  `dagu-premodload-lock-order`（158）、`dagu-single-apfs-mount`（277）、`dagu-staged-apps-mount`（278）。
  `xnu/series` 现为 19 条生效行 = 15 个本地文件 + 4 条外部条目（`component:` ×2、`arch:` ×2）。
- **新增 `scripts/` 组 1 个**：`scripts/dagu-ufs-archive-path.patch`（11）——`dagu.mk:123` →
  `dagu-cc.py apply-patches` 幂等打到 xnu 工作副本，使 `CONFIG_XNU_NATIVE_UFS_ARCHIVE` 能指向
  `package/drivers/UfsDisk` 产出的 `libUfsDisk.a`。
- 存活性/门控更新：`dagu-data-mount-wait` 的 hunk 现落在 `#elif XNU_NATIVE_RAM_BLOCK` 旧分支，
  单容器 defconfig（`CONFIG_XNU_DAGU_SINGLE_APFS=y`）下不参与启动；`dagu-ufs-storage-runtime` 的
  `native_source_storage_start()` 现由 `package/drivers/UfsDisk/iokit/UfsBootstrap.cpp:232` 提供。
- 措辞修正：`package/NativeUfs-dagu` → **`package/drivers/UfsDisk`**（现役存储），旧驱动归档在
  `package/_NO_USE/NativeUfs`；GPU 两个构建脚本随用户态脚本迁到 `scripts/dagu/userland/`；
  显示补丁的 `BOARD_PATCHES` 行号 126 → 135、`apply_board_patches()` 700 → 709；
  `board.toml` 的 os 层 override 行号 312-313 → 223-227。

2026-12-17 撤除 3 个 XNU 补丁（23 → **20** 个；`xnu/series` 19 → **16** 条生效行 = 12 个本地文件
+ 4 条外部条目，取代同日上一条的计数）：
- 删除 `xnu/dagu-lockdown-trace.patch`（186）——lockdown 监听者（62078 / `/var/run/lockdown.sock` 的
  `bind`/`listen`/`accept`）测量已结案；删除 `xnu/dagu-death-report.patch`（48）——进程死因
  （`[dagu] sig` / `[dagu] exit`）测量已结案。两者都是纯打印探针，无功能副作用。
- 删除 `xnu/dagu-data-mount-wait.patch`（31）——单容器 defconfig（`CONFIG_XNU_DAGU_SINGLE_APFS=y` +
  `CONFIG_XNU_OWNER_DATA_MOUNT=n`）下其 hunk 本就落在 `dagu-single-apfs-mount` 降级后的
  `#elif XNU_NATIVE_RAM_BLOCK` 分支，不参与启动。
- **重基 `xnu/dagu-single-apfs-mount.patch`**：它原先把 `native_owner_data_prepare()` 的
  `#if XNU_NATIVE_RAM_BLOCK` 改成 `#if XNU_DAGU_SINGLE_APFS … #elif XNU_NATIVE_RAM_BLOCK`，
  hunk 尾随上下文正是 wait 补丁引入的 `{ … IOSleep(100) … }` 块；撤掉后者后尾随上下文回到原始的
  2 行 `native_ram_block_volume_seed(...)` 调用（`#if`/`#elif` 语义与其余 hunk 完全不变），
  其后的 hunk 因少 17 行整体上移。`dagu-staged-apps-mount.patch` 只调第二个 hunk 的行号
  （`8455 → 8438`），内容不变。（2026-12-17 改为「每次开机刷新 MiI/LS + 保留健康布局」后新增 242 行，
  第一个 hunk 为 `@@ -8149,6 +8149,247 @@`，第二个 hunk（call site）为 `@@ -8230,6 +8471,7 @@`。）
- 验收（现役 `out/dagu/ipados-17.7.11-21H461/dagu/tree/.cache/xnu-work`，40 个受影响文件）：
  按 series 逆序对剩余 12 个本地补丁逐个 `git apply --reverse --check` + `--reverse` → **12/12 PASS**；
  再按正序重新应用 → **12/12 PASS**，且 40 个文件 sha256 与撤除前逐个相同（round-trip 逐字节等价）。
- 注意：`dagu-ufs-storage-runtime` / `dagu-gpu-bringup-register` / `dagu-video-register` 同挤在
  `bsd_init.c` 的 `vfsinit()` 邻域，只有按 series 逆序（video → gpu → ufs）才能逐个通过
  `--reverse --check`；对「已全打的树」单独反向 check 前两个会报 context 不符，属补丁叠加的固有现象，
  不是补丁损坏。

2026-12-17 bsd_init 早启钩子 3 合 1（20 → **18** 个；`xnu/series` 16 → 14 条生效行 = 10 个本地文件
+ 4 条外部条目）：
- 删除 `xnu/dagu-ufs-storage-runtime.patch`（14）/ `dagu-gpu-bringup-register.patch`（17）/
  `dagu-video-register.patch`（15）：三条都只是在 `bsd_init.c` 的 `vfsinit()` 之后各插一个弱调用。
- 新增 `xnu/dagu-board-bsd-init.patch`（6 行新增）：`vfsinit()` 之后只留唯一弱调用
  `dagu_board_init_run_bsd()`，由板级注册表按 `L0..L3` 执行——`L0 hwmon -> L1 apps_smmu_adopt ->
  L2 ufs_storage -> L3 gpu_bringup -> L3 video`，与 `package/core/Board/DaguBoardInit.h` 的
  `DAGU_BOARD_INIT_HOOK_COUNT = 18` 清单一一对应（L4 12 个外设仍由 Display 的
  `dagu_board_init_run_peripherals()` 在 `L0..L3` 已跑后只补 `L4`，L6 仍由
  `dagu_board_init_run_late_gpu()` 在显示 staging 之后执行）。
- 落点不变：补丁仍插在 `dagu-log-kprintf-panic` 之后、`dagu-syshook-mount` 之前；`bsd_init.c`
  hunk 由原 3 个（`-791` / `-796` / `-804`）并为 1 个（`-791,6 +791,12`）。
- 验证（现役 `out/dagu/ipados-17.7.11-21H461/dagu/tree/.cache/xnu-work`）：新补丁 `git apply --check`
  PASS、`git apply --reverse --check` PASS；按 series 逆序退掉剩余 10 个本地补丁 → **10/10 PASS**，
  再正序重新应用 → **10/10 PASS**，最终保持全补丁就绪。
- `package/core/Board/tests/board_init_test.cpp` 同步扩到 18 hook / 304 checks（严格顺序
  `L0 hwmon -> L1 apps_smmu_adopt -> L2 ufs_storage -> L3 gpu_bringup -> L3 video`、`run_bsd` 后
  `run_peripherals` 只跑 L4、重复调用全幂等、NULL 可选钩子安全跳过）。

2026-12-17 归档：USB 控制台的 2 条 XNU 补丁（`dagu-procdiag-export` 454 / `dagu-filecat-export` 109）
移入 **`patches/xnu/usb-console/`**，`series` 改用子目录相对路径
（`usb-console/dagu-procdiag-export.patch`、`usb-console/dagu-filecat-export.patch`），
`patches.py` 的 `series.parent / entry` 原生支持；补丁内容与顺序不变，总数仍 **18**。
「新增补丁」时按子系统放进 `patches/xnu/<子系统>/` 即可，`series` 条目带对应前缀。

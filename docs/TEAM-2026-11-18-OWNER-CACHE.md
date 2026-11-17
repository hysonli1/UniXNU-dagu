# 团队与产出存档：owner cache 卡点取证（2026-11-18）

> 本轮目标：定位「launchd 起来后立即死亡」的准确卡点，并给出可执行的修复计划。
> 本文件记录**谁做了什么、产出在哪、结论是什么**，供后续会话/交接复用。
> 配套计划书：`docs/PLAN-2026-11-18-OWNER-CACHE.md`。

## 1. 团队名册

| 成员 | 职责 | 状态 | 产出 |
|---|---|---|---|
| `lead` | 统筹、综合结论、写计划书 | 运行中 | 本文 + 计划书 |
| `docs-official` | 官方 `UniXNU/docs` 取证（先查文档） | 完成 | `build/analysis-2026-11-18/docs-official.md`（21.9 KB） |
| `precedents` | dizi / sirius / e5 / fuxi / marble / gta4l 等先例 | 完成 | `build/analysis-2026-11-18/precedents.md`（19.7 KB） |
| `dagu-state` | dagu 仓库现状（defconfig/.config/钩子/产物一致性） | 完成 | `build/analysis-2026-11-18/dagu-state.md`（11.1 KB） |
| `xnu-src` | XNU 源码定位（`handle_get_dev_by_role`、owner cache、dyld_flags） | 完成 | `build/analysis-2026-11-18/xnu-code.md`（12.2 KB） |
| `bootlog-panic` | panic 未落盘的根因与修法 | 完成 | `build/analysis-2026-11-18/bootlog-panic.md`（18.8 KB） |
| `reviewer` | 对抗式复核（证伪 8 条主结论 + 5 条验证点） | 完成 | `build/analysis-2026-11-18/review.md`（7.0 KB） |

旧阵容（`xnu-code`、`docs-priorart`、`amfi-binary`、`xnu-exec`、`amfi-disasm`、`xnu-nvram`、
`docs2`、`cs-config`、`ignition-re`）全部 inactive，本轮**未复用**；该 agent 工具没有删除接口，
以「不再引用」代替「清空」。

## 2. 方法学（按用户要求固定下来的顺序）

1. **先官方文档**：`UniXNU/docs/{concepts,drivers,xnu,porting,devices}`；中文版常比英文细。
2. **再看其它项目/同型板子**：`docs/devices/{dizi,sirius*,e5,fuxi*,marble*,gta4l*}.md` 与
   `.vitepress/device-records/*.toml`（**单行上万字，禁止 cat，只能 grep + sed 切片**）。
3. **最后看代码**：XNU 工作副本 `/out/dagu/<os>/<cfg>/tree/.cache/xnu-work`；codegraph 在 Mac
   可用（`/Users/mymac/env/bin/codegraph`），本轮因未建索引以 `grep -rn` + `sed -n` 为主。
4. **交叉复核**：`reviewer` 对主结论逐条证伪，凡「推断」必须标注；被推翻的结论当场更正
   （本轮 C4/C5 被推翻，见 §4）。

## 3. 各成员关键结论（摘要）

### docs-official
- `XNU_OWNER_*` 没有 Kconfig，机制是 `CONFIG_XNU_<NAME> → XNU_<NAME>`（`docs/guide/build-kernel.md:91-92`）。
- `offline-owner-systemos-mount` 由 **arch 层** series 引入（`profiles/arch/arm64/patches/xnu/series:41`），
  默认关闭，只被 `#if XNU_OWNER_CACHE_MOUNT` 包着。
- 前置链硬校验：`OWNER_ROOT_TRUST → CACHE_MOUNT → CACHE_STARTUP → BOOT_MANIFEST → DATA_MOUNT`
  （`scripts/build-xnu-4k-baseline.sh:398-435`）。
- `dyld` bit3 = skipIgnition，且**只在 `CACHE_STARTUP=1` 时才置位**——这就是 dagu 现在
  ignition 照旧运行并去查 role 0x10 的根本原因。
- 官方文档无「Preboot 必须存在」条款，也无替代路径章节；替代方案就是不提供 Preboot、让 ignition 不跑。
- 文档滞后点：`docs/devices/dagu.md` 仍写「无存储组件、无 userdata」，查 dagu 现状**不可信**。

### precedents
- **dizi**（唯一完整跑通）：`dizi-systemos-union.patch` + `native-ufs-allow-unverified=1`；
  union 挂 SystemOS 后 launchd 起来，下一坎是 `mount(8) exit 66`（缺 boot-manifest-hash）。
- **marble-milacy** 因果最干净：开宏前 `no dyld cache` → 开宏后 libSystem 解析成功。
- **e5**：与 dagu 逐字相同的 `role 0x10/ENOENT=2`；官方记录原话
  「…does not provision native Preboot or persistent Data」。
- **fuxi-xrc111**：与 dagu 同构（`root_match_volume_uuid=04769D26…`、`CONFIG_XNU_NATIVE_RAM_BLOCK=y`），
  但它那轮 dyld 段没做完。
- `refs/UniXNU-sm8250-common` 是 SoC 层参考，**不含** owner-cache 补丁（此前判断有误，已更正）。

### dagu-state
- `.config` **陈旧**：defconfig 18:00 加 `CONFIG_XNU_SHENG_PMGR=y`，产物 00:59 的 `.config` 仍是
  17:46 版 → 当前内核 `XNU_SHENG_PMGR=0`（`bsd_init.o.json` 实证）。改 defconfig 必须重跑 `unixnu defconfig`。
- 缺口：defconfig 无任何 `OWNER_CACHE/DATA/UNION` 行；`kernel.py:59-73` 需要 `[root] systemos_volume_uuid`
  （但代码里有默认值 8846FE78，非必需）。
- 产物记账不一致：`payload.json`(01:05) ≠ `payload.img`(01:18)；`boot.json` 指向 `boot-ui4.img`。
- 与「AMFI 通过那轮」相比，board.toml/defconfig 只多了 `packed_data_ramdisk = true`。

### xnu-src
- `handle_get_dev_by_role` **不在 XNU**：字符串在 `kernel/kernel.macho` fileoff 98044686，属
  `com.apple.filesystems.apfs` __TEXT（21H461 原始 kext，经 prelink 装入）。
- owner cache 入口 `kern_exec.c:7052 native_owner_cache_prepare`，唯一调用 `:8189`，
  失败 `panic("offline owner SystemOS mount failed: %d")` @`:8192`；四道门槛见计划书附录。
- 钩子：`native_verified_block_volume_device` / `_root_authorized` / `native_owner_publish_boot_manifest`
  （后者由 `offline-owner-boot-manifest.patch` 在 `IOKitBSDInit.cpp` 内实现，不需要驱动写）。
- `dyld_flags` bit3 = skipIgnition（`kern_exec.c:7166-7170`），写入口 `kern_sysctl.c:2146`（仅 pid1）。
- cache 搜索路径 `vm_unix.c:420-425`；`/System/Cryptexes/OS` → `/private/preboot/Cryptexes/OS`。
- dagu 当前 kernel.macho 里 `offline owner SystemOS mount failed` 0 命中 → 该路线**未编入**。

### bootlog-panic
- panic 正文**根本不进 msgbuf**：flush 挂在 `panic_trap_to_debugger()` 首行（正文还没打印），
  正文走 `consdebug_putc()`，而 `conslog_putc()` 在 debugger 期间早退（`printf.c:854-861`）；
  `debug_buf` 因 `gPanicBase==0` 恒 no-op（缺 dts `pram` + `/chosen/embedded-panic-log-size`）。
  → 「再加一次 flush」无效，必须换数据源。
- 修法优先级：字符捕获环（最小）→ 复活 `gPanicBase`（唯一能带栈快照）→ 只拷 `debug_buf`（空操作）。
- 附带两个真 bug：`boot_log_rounds` 从未赋值（`rounds=0` 恒真）；panic 字符双打是
  `dagu-kprintf-release.patch` 强制串口输出导致同一字符画两次。

### reviewer（对抗复核）
- **推翻** C4：`CONFIG_UNION_MOUNTS` 不是脚本传的，是 `config/MASTER:147` 经 doconf 生成；
  UUID 有代码默认值；钩子**无需**驱动新写；`DEVELOPMENT` 由 `config/MASTER:645` 提供。
- **推翻** C5：三个钩子由 `libVirtioMmioBlock.a` 的单一成员 `NativeVirtioBlock.o` 提供，
  且 `:285-295` 通过 weak `native_ufs_block_authenticates` 桥接到 UFS 窗口
  （`NativeUfs.cpp:2411`），dagu 这条链是可用的。
- **确认** C6（root 初值 `MNT_RDONLY|MNT_ROOTFS`，`vfs_subr.c:1161`）、C7（自伤 panic）、
  C8（panic 不进 msgbuf，路径修正为 `osfmk/kern/printf.c`）。
- `native_owner_publish_boot_manifest` 打开 flag 后由 XNU 自己定义，**不会** link 失败。

## 4. 本轮被更正的判断（避免重复踩坑）

| 曾经的判断 | 更正后 | 教训 |
|---|---|---|
| 「dagu 没有 verified root，必须自写驱动钩子」 | dagu 有 owner 签名 root（`-DNATIVE_VERIFIED_BLOCK=1`），钩子经 weak 桥认 UFS 窗口 | 结论前先 `nm` 内核符号 + 读驱动实现，别用旧印象推断 |
| 「arch 层补丁可能没应用」 | 六个 `offline-owner-*` 已在 arch series，全部已 apply，只是宏为 0 | 「没生效」先查宏/`.config`，再怀疑补丁 |
| 「panic 落盘靠多 flush 一次」 | 正文走另一条通道，flush 读不到 | 先看 writer 的数据源，再谈时序 |

## 5. 复现方式

```bash
# Mac
ls -l /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU-dagu/build/analysis-2026-11-18/
```
每份笔记含完整命令、行号与代码片段，可直接 `grep` 关键词复用。

## 6. 下一步

见 `docs/PLAN-2026-11-18-OWNER-CACHE.md`：任务 A（owner cache union 启用）与任务 B
（panic 落盘），含精确改动、构建命令、判定表与回滚方案。

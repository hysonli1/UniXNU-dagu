# dagu GPU P0：只读寄存器盘点探针

- 目标板：小米平板 5 Pro 12.4（dagu，22081281AC，SM8250-AC / kona，**Adreno 650**，8 GB）。
- 阶段：GPU 移植 **P0（只读盘点）**，判据见 `UniXNU-dagu/docs/research/gpu-a650.md` §4 的 P0 行：
  "证明窗口可读、SMMU/GMU 上电状态、速度档"。
- 本文件描述**现状**（代码 + 构建 + 验证 + 风险），对应改动全部落在设备仓库 `UniXNU-dagu/`，官方仓库 `UniXNU/` 零修改。

---

## 0. 结论摘要

1. 探针是**内核侧**的：`UniXNU-dagu/package/DaguGpuProbe.cpp`（654 行），随 `build kernel` 编进内核，
   由 `fastboot boot` 起一次的同一个内核执行，输出走 `kprintf` → msgbuf → 现有 BootLog 持久化窗口。
2. **默认关闭**：命令行没有 `dagu-gpu-probe=<level>` 时，入口函数在映射任何窗口之前就 return，镜像行为与改动前一致。
3. **只读**：所有窗口用 `IODeviceMemory::withRange(...)->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly)`
   映射，源码里没有任何对窗口的 store；`kIOMapReadOnly` 生效时连误写都会被页表挡住。
4. **按风险排序读**：先 GPUCC(0x3d90000) 与 kgsl-smmu(0x3da0000)，再 apps_smmu(0x15000000) 作对照组，
   再 GMU(0x3d6a000)/RSCC(0x3de0000)，最后才（且只在 level 3）碰 GPU(0x3d00000) 的 4 个字。
5. **可二分**：每个窗口在读之前先把"要读的偏移清单"打一行，之后每读完一个寄存器打一行；
   挂死时日志最后一行就是凶手。另有"连续两个 0xffffffff 就放弃该窗口"和"SMMU ID0 见证值"两道保险。
6. 构建集成：`scripts/build-dagu-gpu-probe.py`（复用 XNU 真实编译记录 `IOPlatformExpert.cpo.json` 生成 clang 命令）
   → `build/dagu-gpu-probe/libDaguGpuProbe.a` → 其 `.o` 另外塞进 `build/sheng-ufs/libShengUfs.a`
   （内核构建脚本唯一 force_load 的板级载体档）→ `patches/shengufs-dagu.patch` 里一行 weak import 调用它。

---

## 1. 交付物与落点

| 文件（`UniXNU-dagu/` 下） | 类型 | 作用 |
|---|---|---|
| `package/DaguGpuProbe.cpp` | 新增 | 探针本体（C++，内核内运行，只读） |
| `scripts/build-dagu-gpu-probe.py` | 新增 | 用内核真实编译记录编译探针、产 `libDaguGpuProbe.a`、把 `.o` 加进载体档 |
| `board.toml` `[kernel] archives` | 改动 | 追加 `"build-dagu-gpu-probe.py"`（排在 `build-sheng-ufs-dagu.py` 之后） |
| `configs/dagu_defconfig` | 改动 | 追加 `CONFIG_XNU_DAGU_GPU_PROBE_ARCHIVE="{tree}/build/dagu-gpu-probe/libDaguGpuProbe.a"`（兼作构建前检查） |
| `patches/shengufs-dagu.patch` | 改动 | 在 `native_source_storage_start()` 末尾（`boot_log_tick(0)` 之后）加 weak-import 调用 |

未改动：`UniXNU/`（`git -C UniXNU status` 保持干净）、`scripts/package.sh`、`board.toml` 的 `kernel_args`（默认不开探针）。

改动量（`git -C UniXNU-dagu diff --stat`）：4 个文件 +20 / −1，另加 2 个新文件
（`package/DaguGpuProbe.cpp` 654 行、`scripts/build-dagu-gpu-probe.py` 152 行）。
**尚未 commit、未 push**（按约束等 review）。

---

## 2. 设计

### 2.1 为什么是内核侧、为什么挂在这个入口

dagu 现在**没有任何 GPU 驱动**（`[components] include` 里无 GPU 项，`CONFIG_XNU_NATIVE_ADRENO` 未开），
所以不存在能拿到 0x3d00000/0x3d6a000/0x3da0000/0x3d90000 的 IOKit provider。探针于是：

1. 直接用 `IODeviceMemory::withRange(phys, bytes)` + `->map(...)` 把物理区间映射进内核（Adreno740 读 AOP cmd-db
   用的同一个调用，`UniXNU/drivers/Adreno740/NativeAdrenoService.cpp:383`）；
2. 被 `NativeUfs.cpp::native_source_storage_start()` 在驱动起来之后调用 —— 这一点很重要：
   - 那一刻 IOKit 已经能映射设备内存、`kprintf` 有消费者；
   - **BootLog 写线程已经启动**（`boot_log_tick(0)`，`log=1` 时起线程，每 400 ms 把 msgbuf 落到 UFS 日志窗）。
     探针必须在它**之后**跑：否则探针若把总线读挂，msgbuf 里的线索永远出不去。
3. 用 weak import 调用（`extern void dagu_gpu_probe_run(void) __attribute__((weak_import)); if (&dagu_gpu_probe_run) ...`），
   和现有 `boot_log_tick` / `native_ufs_log_*` 同一套路：探针 archive 不在时是 no-op，**可随时整体摘掉**。

> **诚实边界**：BootLog 写线程每 `LogPeriodMs = 400`（`package/BootLog.cpp`）才落盘一次，
> 所以真挂死时**最多可能丢掉最后约 400 ms 的输出**（通常是一两行）。二分时以"已落盘的最后一行"为界，
> 再用 §6.2 的规则往下判一级即可。另外，如果挂死把执行该读的 CPU 核连中断一起卡住，
> 写线程也可能一起停 —— 这正是要求"先 level 1、逐级加码"的原因。

调用点在 `patches/shengufs-dagu.patch` 的第 4 个 hunk（`native_source_storage_start`）：

```c
  // Start the persistent log writer (log=1). The window is available after the driver starts.
  extern void boot_log_tick(unsigned);
  boot_log_tick(0);
  // dagu: read-only GPU/GMU/SMMU/GPUCC inventory (package/DaguGpuProbe.cpp). ...
  extern void dagu_gpu_probe_run (void) __attribute__((weak_import));
  if (&dagu_gpu_probe_run) dagu_gpu_probe_run ();
}
```

### 2.2 开关（boot args）

`board.toml` 的 `[payload] kernel_args` 先加参数，再重建 payload + bootimg（AGENTS.md §4.5，否则镜像里是旧参数）：

| 参数 | 默认 | 含义 |
|---|---|---|
| `dagu-gpu-probe=<0..3>` | 0（**关闭**） | 0=不做事；1=GPUCC+SMMU；2=+apps_smmu+GMU+RSCC；3=+GPU(RBBM/CP) |
| `dagu-gpu-probe-gpu=<n>` | 4 | level 3 时 GPU 窗口最多读几个字（上限 16） |
| `dagu-gpu-probe-smmu=<n>` | 8 | 打印多少对 SMR/S2CR（上限 32） |

例：`kernel_args = [..., "log=1", "dagu-gpu-probe=2"]`。
建议顺序：**先 level 1**（只碰最安全的两个块）→ 读日志 → 再 level 2 → 再 level 3。

### 2.3 只读与"失败只打印"

- 映射优先请求 `kIOMapReadOnly`；失败才退回可写映射，但源码中依旧只有 load。
- 没有任何 `panic()`、没有 reset、没有重试循环，也没有对窗口的 store。
- 单次读本身没有超时手段（ARM64 内核态无法给 AHB 访问套 setjmp），所以用三层**软件边界**代替：
  1. **读前公告**：`dagu-gpu: window gmu @0x3d6a000 bytes=0x30000 level=2 reading 9 of 9: 0x14000 0x14004 ...`
  2. **逐条读后打印**：`dagu-gpu:   gmu CM3_SYSRESET +0x14000 = 0x… all-ones`
  3. **连续 2 个 `0xffffffff` 即放弃该窗口**（`dagu-gpu: gmu abandoned: 2 consecutive all-ones reads`）。
- **见证值（liveness witness）**：第一次读到 SMMU `ID0`（0x3da0020 或 0x15000020）时记下它的值；
  之后**每次读之前**都重读这个 ID0 作对比。ID0 是硬连线识别寄存器，值变了就说明总线不再正常应答 →
  立刻 `dagu-gpu: LIVENESS LOST: … stopping`，后面的窗口一个都不碰。

### 2.4 输出长什么样（判读用）

```
dagu-gpu: probe start level=2 gpu_words=4 smr_pairs=8 (read-only)
dagu-gpu: expected chip id 0x06050002 (a650), windows 3d00000/3d6a000/3da0000/3d90000
dagu-gpu: window gpucc @0x3d90000 bytes=0x9000 level=1 reading 9 of 9: 0x0106c 0x01540 ...
dagu-gpu:   gpucc    CX_GDSCR (gpu_cx_gdsc)      +0x0106c = 0x80000000 value
...
dagu-gpu: window gpucc: ro=1 reads=9 decoded=9 distinct=6 zeros=0 ones=0 => ACCESSIBLE
dagu-gpu:   gpucc cx_gdscr pwr_on=1 sw_collapse=0 (0 = CX collapsed)
dagu-gpu: window smmu @0x3da0000 ... 
dagu-gpu:   smmu scr0=0x… id0=0x… id1=0x… id2=0x… gfsr=0x…
dagu-gpu:   smmu num_smr=6 (dmesg: 6 register groups) match=yes
dagu-gpu:   smmu reading 6 SMR/S2CR pair(s) of 6
dagu-gpu:   smmu smr[0]=0x… valid=0 id=0x0 mask=0x0 s2cr[0]=0x… type=0 cbndx=0
...
dagu-gpu: window apps_smmu @0x15000000 ...
dagu-gpu:   apps_smmu num_smr=87 (dmesg: 87 register groups) match=yes
...
dagu-gpu: summary gpucc=ok smmu=ok gmu=ok rscc=ok apps_smmu=ok gpu=skipped liveness=ok
dagu-gpu: done (no register was written)
```

（level 3 时，GPU 窗口那一段之前会多打两行说明：

```text
dagu-gpu: gpu window sits behind the GX power domain; 4 word(s)
dagu-gpu: rbbm_gpu_idle: no such register on a6xx; idle is a bit of RBBM_STATUS (dword 0x210)
dagu-gpu: rbbm_status: raw value printed below; the CPU must not decode busy/fault bits without power
```
）

窗口末行的 `=>` 判定：

| 判定 | 含义 |
|---|---|
| `ACCESSIBLE` | 至少读到 2 个不同的值，块是活的 |
| `STATIC-ZERO` | 全部读回 0（该域可能未上电/在复位，但**总线应答正常**） |
| `STATIC-ONES` / `DEAF` | 全部 0xffffffff，典型的浮空/未开时钟 |
| `PARTIAL-DEAF` | 读到一半变 0xffffffff 后被中止 |
| `NO-MAPPING` | `IODeviceMemory`/`map()` 拒绝（地址不合法或无可映射内存） |

---

## 3. 寄存器表与偏移来源

### 3.1 窗口表

| 窗口 | 物理基址 | 大小 | DT 节点（stock FDT） | 探针级别 | 风险 |
|---|---|---|---|---|---|
| `gpucc` | `0x03d90000` | `0x9000` | `qcom,gpucc-kona` | 1 | 低（AHB 常开） |
| `smmu` | `0x03da0000` | `0x10000` | `qcom,kgsl-smmu@3da0000` | 1 | 低 |
| `apps_smmu` | `0x15000000` | `0x10000` | `iommu@15000000` | 2 | 低（对照组） |
| `gmu` | `0x03d6a000` | `0x30000` | `qcom,gmu@3d6a000` | 2 | 中（CX 域） |
| `rscc` | `0x03de0000` | `0x10000` | `kgsl-3d0` 的 `reg[2]` | 2 | 中（与 GMU 同域） |
| `gpu` | `0x03d00000` | `0x40000` | `qcom,kgsl-3d0@3d00000` | 3 | **高（GX 域，可能挂总线）** |

窗口地址来源：`docs/HW-INVENTORY.md` §2（GPU 块表、IRQ 300/304/305、SMMU 0x3da0000+TCU 0x3dc2000）、
`docs/research/gpu-a650.md` §3.2 窗口表；窗口基址常量与 `refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650GmuPower.h:26-32`
（`A650_GPU_BASE_*`）逐项一致。

### 3.2 GPUCC（`0x3d90000`，偏移为字节）

| 名称 | 偏移 | 说明 | 来源 |
|---|---|---|---|
| `CX_GDSCR`（gpu_cx_gdsc） | `0x0106c` | bit31 `PWR_ON`，bit0 `SW_COLLAPSE`；= dmesg 的 `0x3d9106c` | `A650GmuPower.h:62`、`HW-INVENTORY.md:173` |
| `CX_GDS_HW_CTRL` | `0x01540` | votable GDSC 的 hw_ctrl | `A650GmuPower.h:64` |
| `GX_GDSCR`（gpu_gx_gdsc） | `0x0100c` | bit31 PWR_ON；GX 由 GMU 掌管 | `A650GmuPower.h:63`、`HW-INVENTORY.md:173` |
| `CC_AHB_CLK` | `0x01078` | `gpu_cc_ahb_clk`：bit31 `CLK_OFF`、bit0 `ENABLE` | `A650GmuPower.h:65` |
| `CC_SMMU_VOTE_CLK` | `0x05000` | `gpu_cc_hlos1_vote_gpu_smmu_clk` | `A650GmuPower.h:71` |
| `CC_CX_GMU_CLK` | `0x01098` | `gpu_cc_cx_gmu_clk`（wake/sleep 字段） | `A650GmuPower.h:66` |
| `CC_CXO_CLK` | `0x0109c` | `gpu_cc_cxo_clk` | `A650GmuPower.h:67` |
| `GMU_RCGR` | `0x01120` | `gpu_cc_gmu_clk_src`（cmd_rcgr） | `A650GmuPower.h:72` |
| `PLL1_MODE` | `0x00100` | `gpu_cc_pll1`（只读） | `A650GmuPower.h:73` |

### 3.3 kgsl-smmu（`0x3da0000`）与 apps_smmu（`0x15000000`）

ARM SMMU-500 全局寄存器空间 0，两个窗口用同一张表（`A650GmuPower.h:92-99`）：

| 名称 | 偏移 | 说明 |
|---|---|---|
| `SCR0` | `0x000` | 安全配置 |
| `ID0` | `0x020` | **bit[7:0] = NUMSMR**，即 arm-smmu 打印的 "N register groups" |
| `ID1` | `0x024` | 架构/版本字段 |
| `ID2` | `0x028` | 保留/实现相关 |
| `GFSR` | `0x048` | 全局 fault 状态（只读快照） |
| `SMR(n)` | `0x800 + 4n` | stream match：bit31 `VALID`、bit[30:16] `MASK`、bit[15:0] `ID` |
| `S2CR(n)` | `0xc00 + 4n` | bit[1:0] type（0=fault,1=translate,2=bypass）、bit[15:8] CBNDX |

**判据对齐**（`docs/HW-INVENTORY.md` §8.8）：

- `kgsl-smmu` = **6 register groups** → 期望探针打印 `num_smr=6 match=yes`；
  ID0 低 8 位就是这个数（kit 的 `A650GpuSmmuNumSmrs(id0) = id0 & 0xff`，`A650GmuPower.h:208`）。
- IOMMU group 32–35（`gmu_user`/`gmu_kernel`/`gfx3d_user`/`gfx3d_secure`）是 **stream→group 的映射**，
  不是 ID 寄存器，探针不去推断，只把 SMR/S2CR 原始值打出来当基线。
- `apps_smmu` = **87 register groups**（同 §8.8）→ 期望 `num_smr=87 match=yes`。
  它是**对照组**：同一个 SoC、常开、与我们无关。若 `apps_smmu` 读得出来而 `kgsl-smmu` 读不出来，
  差异就只可能来自 GPU 侧的电源/时钟状态，而不是"我们不会读 SMMU"。

### 3.4 GMU（`0x3d6a000`，偏移换算自 dword）

GMU 寄存器在 `a6xx_gmu.xml.h` 里是 **dword 偏移**，探针表里换算成字节（×4）：

| 名称 | dword | 字节 | 说明 | 来源 |
|---|---|---|---|---|
| `CM3_SYSRESET` | `0x5000` | `0x14000` | 读回 **1 = CM3 处于复位**（冷启动前应当如此） | `A650Gmu.c:10` |
| `CM3_BOOT_CONFIG` | `0x5001` | `0x14004` | boot 配置 | `A650Gmu.c:10` |
| `CM3_FW_INIT_RESULT` | `0x501c` | `0x14070` | 固件初始化结果字（GMU 固件"版本/就绪"信息的落点） | `A650Gmu.c:10`、`:141` |
| `CM3_CFG` | `0x502d` | `0x140b4` | CM3 配置 | `A650Gmu.c:10` |
| `HFI_CTRL_STATUS` | `0x5180` | `0x14600` | bit0 = HFI 就绪 | `A650Gmu.c:13`、`:148` |
| `HFI_SFR_ADDR` | `0x5182` | `0x14608` | chip id 编码在**这个**寄存器的写入值里 | `A650Gmu.c:13` |
| `HFI_QTBL_INFO` | `0x5184` | `0x14610` | 队列表信息 | `A650Gmu.c:13` |
| `GMU2HOST_INTR_INFO` | `0x5192` | `0x14648` | CM3 → host 中断状态 | `A650Gmu.c:15` |
| `AO_HOST_INTR_STATUS` | `0x9305` | `0x24c14` | AO 侧 fault 状态（`AO_FATAL=0x29`） | `A650Gmu.c:17`、`:29` |

> **关于"GMU `GMU_CORE_*` 版本寄存器"**：全仓 grep 与 `A650Gmu.c` 的寄存器枚举里**没有** `GMU_CORE_*` 这个名字空间；> a6xx 这一代 GMU 的只读"版本/状态"信息落在上表的 `CM3_FW_INIT_RESULT` / `CM3_CFG` / `HFI_CTRL_STATUS` /
> `HFI_SFR_ADDR`（chip id 0x06050002 就编码在 HFI_SFR_ADDR 的写入值里）。探针按这个事实打印，并在日志里
> 明说一句 `note: a6xx_gmu.xml.h has no GMU_CORE_* version registers`，避免后来人拿错名字去查。

> **偏移自洽性交叉验证**（顺手做的一个 sanity check）：`AO_HOST_INTR_STATUS` = dword `0x9305` = 字节 `0x24C14`
> → 绝对 `0x3d8EC14`，而 Adreno740 那份从 XML 生成的表里 `A740_GPU_GMU_AO_GMU_CGC_MODE_CNTL` = dword `0x23b09`
> = 字节 `0x8EC24` → 绝对 `0x3d8EC24`。两份互相独立的资料落在同一个 GMU AO 块里（相差 0x10），
> 说明"GMU 窗口 + dword×4"的换算是对的，也说明 AO 寄存器确实在 `0x3d6a000+0x30000` 覆盖范围内。

### 3.5 RSCC（`0x3de0000`）

| 名称 | dword | 字节 | 来源 |
|---|---|---|---|
| `RSC_STATUS0_DRV0` | `0x004` | `0x010` | `A650Gmu.c:22` |
| `SEQ_BUSY_DRV0` | `0x101` | `0x404` | `A650Gmu.c:24`（冷启动阶段 1 读它判断 RSC 空闲） |

### 3.6 GPU（`0x3d00000`，level 3，默认只读 4 个字）

| 名称 | dword | 字节 | 说明 | 来源 |
|---|---|---|---|---|
| `RBBM_STATUS` | **`0x210`** | **`0x00840`** | GPU 空闲/忙状态 | `NativeAdrenoA740HwInit.h:39`、`A650GmuPower.h:102` |
| `RBBM_INT_0_STATUS` | `0x201` | `0x00804` | 中断状态 | `NativeAdrenoA740HwInit.h:40` |
| `RBBM_STATUS3` | `0x213` | `0x0084c` | 第二状态字 | `NativeAdrenoA740HwInit.h:45` |
| "`0x3d00040`" | `0x010` | `0x00040` | **原样打印**，见下方说明 | — |
| `CP_HW_FAULT` | `0x821` | `0x02084` | CP 硬件 fault（编进表但默认不读） | `NativeAdrenoA740HwInit.h:41` |
| `CP_INTERRUPT_STATUS` | `0x823` | `0x0208c` | CP 中断状态（默认不读） | `NativeAdrenoA740HwInit.h:42` |

> **`RBBM_STATUS` 到底在 `0x3d00040` 还是 `0x3d00840`？** 两处独立的仓库内定义都指向 dword `0x210`：
> `UniXNU/drivers/Adreno740/NativeAdrenoA740HwInit.h:39`（`A740_RBBM_STATUS 0x00210`，dword）与
> `refs/.../A650GmuPower.h:102`（`A650_RBBM_STATUS_BYTES (0x0210 * 4u)`，明确注释 "dword offset -> byte"）。
> 所以 a6xx/a7xx 这一代的 `RBBM_STATUS` = `0x3d00840`；`0x3d00040`（dword 0x10）是 a3xx/a4xx 时代的偏移。
> 探针**两个都打印**：既给出正确的 `RBBM_STATUS`，也把 `0x3d00040` 的原始值记录下来，避免两边口径打架。

> **`RBBM_GPU_IDLE`**：a6xx 没有独立的 `RBBM_GPU_IDLE` 寄存器；这一代的"GPU 空闲"是 `RBBM_STATUS` 里的忙位
> （Linux `a6xx_gpu.c` 用 `RBBM_STATUS` 的 GPU_BUSY_IGN_AHB 位判空闲；`NativeAdrenoRing.h:180` 的注释同义）。
> 探针打印 `RBBM_STATUS` 原值，不猜位定义。

### 3.7 一次性写清：哪些寄存器**没有**读

`speed_bin`（`qfprom@780000` 0x419b bits 5:3）、`gpu_lm_efuse@45c8`（isense）：在 QFPROM 上，
不属于 GPU 窗口，留给 P1 的电源/频率阶段；`UCHE_TRAP_BASE`、`CP_*_BASE` 等写入型寄存器全部不碰。

---

## 4. 构建集成

### 4.1 编译流程（`scripts/build-dagu-gpu-probe.py`）

`build kernel` 的 archive 阶段按 `board.toml [kernel] archives` 顺序执行每个条目；探针条目排在
`build-sheng-ufs-dagu.py` 之后。脚本做三件事：

1. 读 `build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json`
   —— XNU 真实编译记录，把 `file` 换成 `package/DaguGpuProbe.cpp`、`-o` 指向
   `build/dagu-gpu-probe/DaguGpuProbe.o`，再补 `-Wall -Wextra -Werror -fno-exceptions -fno-rtti`。
   于是探针与内核其它 C++ 目标用**同一套** `-fapple-kext / -nostdlibinc / -mkernel / -mios-version-min`
   与 Kernel.framework 头文件（这就是"target triple `arm64-apple-ios17.0`、静态库"在本仓库的落地方式，
   见 `scripts/unixnu/kernel.py:100-108` 的 `DARWIN_TRIPLE`）；
2. `xcrun ar rcs build/dagu-gpu-probe/libDaguGpuProbe.a DaguGpuProbe.o`；
3. 把同一个 `.o` 追加进 `build/sheng-ufs/libShengUfs.a`。

**第 3 步为什么必须存在**：`UniXNU/scripts/build-xnu-4k-baseline.sh:604-680` 里可链接的板级 archive 是**固定列表**
（`XNU_UFS_ARCHIVE`、`XNU_NATIVE_ADRENO`、`XNU_ARMVIRT_PLATFORM` …），没有任何环境变量能新增一个。
官方仓库不可改，所以探针走**现有载体档** `libShengUfs.a`（`XNU_NATIVE_UFS=1` 时被 `-Wl,-force_load`）——
`BootLog.cpp`、`native_source_storage_parent.cpp`、`NativeRamBlock.o` 已经是这么搭车的。
脚本最后用 `xcrun nm -g` 断言 `dagu_gpu_probe_run` 真的在库里，两个方向都验证一遍。

### 4.2 defconfig 开关

```text
CONFIG_XNU_DAGU_GPU_PROBE_ARCHIVE="{tree}/build/dagu-gpu-probe/libDaguGpuProbe.a"
```

`kernel.py:190-194` 会在 archive 阶段之后检查每个 `XNU_*_ARCHIVE` 指向的 `.a` 是否存在，
所以这个键同时是"探针脚本没跑/产物没出"的构建期断言：**要摘掉探针，必须同时删 board.toml 的 archive 条目和这一行**。

### 4.3 构建命令

```bash
cd /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export CLANG_BIN=$HOME/env-llvm15/bin
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8
python3 ./unixnu defconfig dagu_defconfig -D ../UniXNU-dagu --out ../UniXNU-dagu/out   # defconfig 变了必须先跑
python3 ./unixnu build kernel -D ../UniXNU-dagu --out ../UniXNU-dagu/out
```

等价于现成的 `/tmp/dagu-owner-build.sh`（它多跑 payload + bootimg）。

---

## 5. 验证

### 5.1 构建证据（本次实测）

命令：`bash /tmp/dagu-owner-build.sh`（= `defconfig` + `build kernel` + `build payload` + `bootimg`，Mac 主机）。

| 项 | 值 |
|---|---|
| 结果 | `KERNEL_RC_TRY1=0`，`=== done Wed Nov 18 14:43:03 CST 2026 ===`，`BOOTCHAIN_FAILED` 未出现 |
| 内核（改动前基线） | `3cf7598a93502482591cb1607e9f715708652a3a53425c2274e3c91973173656` |
| 内核（**本次，含探针**） | **`d15434866cda23cfc2d08a3bc32a99514da1fcea11bfb7da1d2b484cc52dbb1f`** |
| `kernel.macho` | 127,467,520 B，mtime `2026-11-18 14:42` |
| payload | `ffdabf932522f344bce1726497bc7ef8d8e8b8efb954b4b6d43a45493d62621b` |
| boot image | `4f9a383c81ddaa0ed85d883ad5da5f72ff7a3cb58770a0326a67ca5d00825645`（169,930,752 B 级） |
| 探针编译告警 | `build/dagu-gpu-probe/DaguGpuProbe-compile.log` 为 **0 字节**（`-Wall -Wextra -Werror` 通过） |

**"字符串里能看到探针打印"**（这是"真的编进去了"最直接的证据）：

```text
$ strings -a kernel/kernel.macho | grep -c "^dagu-gpu:"
30
$ strings -a kernel/kernel.macho | grep "^dagu-gpu:" | head -8
dagu-gpu: probe start level=%u gpu_words=%u smr_pairs=%u (read-only)
dagu-gpu: expected chip id 0x06050002 (a650), windows 3d00000/3d6a000/3da0000/3d90000
dagu-gpu: gpu window sits behind the GX power domain; %u word(s)
dagu-gpu: rbbm_gpu_idle: no such register on a6xx; idle is a bit of RBBM_STATUS (dword 0x210)
dagu-gpu: window gpu @0x3d00000: SKIPPED (needs level %u)
dagu-gpu: summary
dagu-gpu: done (no register was written)
dagu-gpu: window %s @0x%llx bytes=0x%x level=%u reading %u of %u:
```

**符号**（内核全局符号表里能找到入口，说明 archive 被 force_load 并参与链接）：

```text
$ xcrun nm -g kernel/kernel.macho | grep dagu_gpu_probe
fffffff00bfa0c24 S _dagu_gpu_probe_run
```

**载体档链路**（探针对象确实进的是被内核构建 `-force_load` 的那个库）：

```text
$ xcrun ar t tree/build/sheng-ufs/libShengUfs.a
__.SYMDEF SORTED
native_source_storage_parent.o
IOBlockStorageDevice.o
NativeUfs.o
BootLog.o
NativeRamBlock.o
DaguGpuProbe.o                      <-- 新增成员
$ xcrun nm -g tree/build/sheng-ufs/libShengUfs.a | grep dagu_gpu_probe_run
                 U _dagu_gpu_probe_run    <-- NativeUfs.o 的 weak 引用
0000000000000000 T _dagu_gpu_probe_run    <-- DaguGpuProbe.o 的定义
$ xcrun nm -g tree/build/dagu-gpu-probe/libDaguGpuProbe.a | grep dagu_gpu_probe_run
0000000000000000 T _dagu_gpu_probe_run
```

**默认关闭的证据**（payload 里的 kernel_args 没有探针参数，说明这次构建出厂的镜像行为不变）：

```text
payload.json kernel_args = -v serial=3 native-ufs-root=1 native-ufs-diagnostics=1 log=1 msgbuf=1048576 data-persist=2
```

**只读性质的复核**：`package/DaguGpuProbe.cpp` 里访问窗口的地方只有 `LoadWord()` 一处，
它返回 `*reinterpret_cast<const volatile uint32_t *>(w->base + offset)`（纯 load）；
全文件 grep 不到对 `base` 数组元素的赋值。

```bash
grep -nE '(base)\[[^]]*\] *=[^=]|\* *reinterpret_cast<[^>]*\*> *[a-z_]+ *= *[^=]' package/DaguGpuProbe.cpp
# 无输出
```

**与官方仓库的隔离**：`git -C UniXNU status --short` 只有两个**改动前就存在**的未跟踪子模块目录
（`drivers/DarwinBoot`、`kits/VerifiedRoot`），没有任何被改动的文件。

### 5.2 上机验证步骤

1. 把 `dagu-gpu-probe` 加进 `board.toml` 的 `[payload] kernel_args`（**先 level 1**）：
   `kernel_args = [..., "log=1", "msgbuf=1048576", "data-persist=2", "dagu-gpu-probe=1"]`，
   然后 `unixnu build payload` + `bootimg`（改 boot args 必须重建，否则镜像里是旧参数）。
2. Windows 侧 `fastboot boot` 走一次（`boot\dagu-boot.img`）。
3. 取日志（Windows）：
   ```powershell
   python scripts\bootlog-tools\pull-bootlog.py
   python UniXNU-dagu\docs\bootlog-tools\read-sheng-log.py --decode bootlog.bin --out bootlog\
   Select-String -Path bootlog\* -Pattern "dagu-gpu:"
   ```
4. 判读（level 1 期望）：
   - `dagu-gpu: summary gpucc=ok smmu=ok gmu=notread rscc=notread apps_smmu=notread gpu=skipped liveness=ok`
   - `gpucc` 两个 GDSC `pwr_on=` 与 `sw_collapse=` 说明 CX/GX 是否已上电（冷启动应为 collapse）；
   - `smmu num_smr=6 match=yes` → 与 vendor dmesg 的 6 register groups 对齐，证明 SMMU 读路径正确。
5. 逐级加码：level 2（GMU/RSCC/apps_smmu 对照组）、level 3（GPU 窗口，先 `dagu-gpu-probe-gpu=2`）。

### 5.3 判读表

| 观察 | 结论 | 下一步 |
|---|---|---|
| `gpucc=ok`，`cx_gdscr pwr_on=1` | CX 已上电（很可能是 UEFI/ABL 留下的状态） | 直接做 level 2 |
| `gpucc=ok`，`pwr_on=0 sw_collapse=1` | CX 掉电，符合冷启动预期 | P1 要自己开 GDSC |
| `smmu=ok` 且 `num_smr=6` | GPU SMMU 可读且与 dmesg 一致 | 继续 |
| `smmu=static/ones` | SMMU 未开时钟（`gcc_gpu_cfg_ahb` 没开） | 先做 P1 mode 2 |
| `apps_smmu=ok, smmu=static` | 读路径没问题，是 GPU 侧电源/时钟 | 同上 |
| `gmu=ok`，`cm3_sysreset=1` | GMU 在复位中（正常冷启动前态） | P2 可以从复位释放开始 |
| `gmu` 读挂死（日志停在公告行） | CX 未上电就读 GMU → AHB 不回 | 回退到 level 1，等 P1 |
| `gpu=ok` 且 `RBBM_STATUS` 有值 | GX 竟然可读（少见） | 记录基线，P3 前先用它判 idle |

---

## 6. 风险与二分法

### 6.1 风险清单

| # | 风险 | 后果 | 本探针的处理 |
|---|---|---|---|
| 1 | GX/GPU 未上电时读 `0x3d00000` 挂总线 | 内核在该 load 上停住（无 panic，日志断在最后一行） | 只在 level 3 读，且默认只读 4 个字；读前公告 + 逐条打印 |
| 2 | GMU/RSCC 在 CX 掉电时读挂死 | 同上 | level 2 才读，先读 GPUCC/SMMU 判断电源 |
| 3 | 读回全 1（浮空）被误当数据 | 结论错 | 每窗口统计 `all-ones`，连续 2 个就 `abandoned`，判 `DEAF` |
| 4 | 设备内存映射失败 | 探针什么都不做 | `NO-MAPPING` 单独一种判定，不 panic |
| 5 | 内核态无法捕获 SError/外部 abort | 读不存在的地址 = 直接 panic 或挂死 | 只读 DT 里真实存在的窗口；地址全部来自 stock FDT |
| 6 | 误写寄存器 | 改坏硬件状态 | `kIOMapReadOnly` + 源码无 store（`grep -n '=\|store'` 可复核） |
| 7 | 探针 archive 没被链接 | 静默无效 | defconfig `*_ARCHIVE` 构建期断言 + `nm` 校验 + 上机看日志 |

### 6.2 如果板子在 P0 挂死：二分定位流程

**先确定"挂在哪"**（日志最后一行）：

1. 最后一行是 `dagu-gpu: window X @0x… reading N of M: …`（公告行，后面没有任何寄存器行）
   → 挂在该窗口**第一个**要读的偏移，直接把 `dagu-gpu-probe=<更低级别>` 重试。
2. 最后一行是某条 `= 0x… ` 寄存器行
   → 挂在**列表里它的下一个**偏移（下一行没打出来）。公告行里有完整的偏移顺序，能精确指认。
3. 最后一行是 `dagu-gpu: summary …` 之前就断了、且没有窗口行
   → 挂在窗口**映射**（`IODeviceMemory::withRange`/`map`）；把该窗口从探针表里临时注释掉（只改设备仓库）。
4. 完全没有 `dagu-gpu:` 行
   → 不是探针挂的（boot arg 没生效 / 日志没取到 / 内核更早的地方就停了）；先确认 `log=1` 与 BootLog 本身。

**再按"级别"收缩**（每级只增一个块）：

| 步骤 | 命令 | 通过判据 |
|---|---|---|
| A | `dagu-gpu-probe=1` | 出现 `summary … gpucc=… smmu=…`，其余 `notread` |
| B | 只读 GPUCC：临时把 `kWindows[kWinSmmu].level` 调成 2 | `gpucc=ok`，`smmu=notread` |
| C | 只读 SMMU：临时把 GPUCC 的 level 调成 2、SMMU 保持 1 | `smmu=ok`，`gpucc=notread` |
| D | `dagu-gpu-probe=2` | 追加 `apps_smmu`/`gmu`/`rscc` 三行 summary |
| E | `dagu-gpu-probe=3 dagu-gpu-probe-gpu=1` | `gpu` 只读 `RBBM_STATUS` 一个字 |

**如果 panic**（不是挂死）：panic 文本里有 `FAR`（fault address）与 `ESR`。用 FAR 反推：

| FAR | 谁 |
|---|---|
| `0x3d00840` | GPU 窗口 `RBBM_STATUS`（level 3） |
| `0x3d7e000` | GMU `CM3_SYSRESET`（level 2） |
| `0x3da0020` | kgsl-smmu `ID0`（level 1） |
| `0x1500020` | apps_smmu `ID0`（level 2） |
| `0x3d9106c` / `0x3d9100c` | GPUCC GDSC（level 1，最不该挂的一个） |

**最低限度的安全姿势**：第一次上机只跑 `dagu-gpu-probe=1`；确认 `gpucc=ok` 且 `smmu` 有反应后再往上加。
只要日志里出现 `LIVENESS LOST` 或某窗口 `DEAF`，就不要继续加级别——那是总线不再正常应答的直接证据。

### 6.3 已知未覆盖 / 后续（P1 及以后）

- 没有读 QFPROM 的 `speed_bin`（0x780000+0x419b bits 5:3）与 isense efuse：不属于 GPU 窗口。
- 没有读 `TCU 0x3dc2000`、`cx_dbgc 0x3d61000`、`isense 0x3d8b000`、`qdss_gfx 0x6900000`：留到需要时再加一行。
- 没有做真正的异常捕获（XNU 内核态做不到），所以"读挂死"只能靠公告行 + 判读表定位。
- ZAP/PIL 区在 bank0（`0x8681a000`），dagu 目前只拥有 bank1 —— 这是 `gpu-a650.md` §6.2 的头号风险，
  与本探针无关，但 P2 之前必须解决。

---

## 7. 复核清单（review 用）

```bash
# 1. 官方仓库必须干净
git -C UniXNU status --short          # 期望：空（drivers/DarwinBoot 等子模块未跟踪项为既有状态）

# 2. 设备仓库只含本次改动
git -C UniXNU-dagu status --short
#  M board.toml
#  M configs/dagu_defconfig
#  M patches/shengufs-dagu.patch
# ?? package/DaguGpuProbe.cpp
# ?? scripts/build-dagu-gpu-probe.py

# 3. 补丁两个方向都可应用
git -C UniXNU-dagu/drivers/ShengUfs apply --check --reverse $PWD/UniXNU-dagu/patches/shengufs-dagu.patch

# 4. 探针确实进了内核
strings <out>/dagu/ipados-17.7.11-21H461/dagu/kernel/kernel.macho | grep -c "dagu-gpu:"
xcrun nm -g <out>/dagu/.../tree/build/sheng-ufs/libShengUfs.a | grep dagu_gpu_probe_run
```

**回滚**：从 `board.toml [kernel] archives` 删掉 `"build-dagu-gpu-probe.py"`，删掉 defconfig 的
`CONFIG_XNU_DAGU_GPU_PROBE_ARCHIVE` 行，`rm -rf out/dagu`（树缓存不会自愈，AGENTS.md §4.4），重建。
`patches/shengufs-dagu.patch` 里的调用是 weak import，缺 archive 时自动 no-op，可以保留。

# dagu GPU P1a：最小上电序列探针（可写寄存器）

- 目标板：小米平板 5 Pro 12.4（dagu，22081281AC，SM8250-AC / kona，**Adreno 650**，8 GB）。
- 阶段：GPU 移植 **P1a（写入版最小上电序列）**，承接 P0（只读盘点，见 `plans/gpu-p0-probe.md`）。
- 本文件描述**现状**：代码、构建、上机用法、寄存器判读、风险与挂死定位。改动全部落在设备仓库
  `UniXNU-dagu/`；官方仓库 `UniXNU/` 零修改，`scripts/package.sh`、`patches/xnu/experimental/` 未动。
- 算法来源（只读参考）：`refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650GmuPower.{c,h}`
  （SM8250 / A650 分阶段 power-on，纯 C，主机测试见 `A650GmuPowerTests.c`）。

---

## 0. 结论摘要

1. 参考实现 `A650GmuPower.c/.h` **逐字节复制**到 `UniXNU-dagu/package/`，算法零改动、未裁剪
   （连本阶段用不到的 AOP command-DB 解析也保留）。
2. 新增 `package/DaguGpuPowerProbe.cpp`：映射 7 个窗口为**可写**
   （`kIOMapAnywhere | kIOMapInhibitCache`），实现 `A650GpuIo` 的
   `read32/write32/barrier/delay_us`，按 boot arg `dagu-gpu-power=<mode>[,down]` 驱动参考序列。
3. **默认关闭**：没有 `dagu-gpu-power=<mode>` 时入口在映射之前 return。`board.toml` 的
   `kernel_args` **没有**加这个参数（出厂保持关闭），用法只写在本文件里。
4. **每次写之前**打印 `W <窗口> +<偏移> old=… new=…`，写后 `dsb sy` 回读并打印
   `^ … = 0x… pwr_on=…/clk_off=…/src_sel=…`；即使挂总线，持久化日志的最后一行就能定位到
   窗口与偏移（读操作同样先打印前缀再 load，形成"半行"标记）。
5. mode 3/6 之后**只读**抓一组 P2 入口证据：GMU `CM3_SYSRESET`/`CM3_FW_INIT_RESULT`/`HFI_*`
   与 GPU `RBBM_STATUS`；mode 2 不抓。`RBBM_STATUS` 放在最后，因为 GX 未上电时它最可能挂总线。
6. `<mode>,down` 在序列/证据之后把 GX、CX 依次 collapse 回去（只写 `pwr_on=1` 的那个），
   把硬件留在 P1a 之前的状态。
7. 构建集成：新脚本 `scripts/build-dagu-gpu-power-probe.py` 用内核真实编译记录编
   `A650GmuPower.o`（C）与 `DaguGpuPowerProbe.o`（C++），产
   `build/dagu-gpu-power-probe/libDaguGpuPowerProbe.a`，并把两个 `.o` 塞进
   `build/sheng-ufs/libShengUfs.a`（内核构建在 `XNU_NATIVE_UFS=1` 下 `-force_load` 的板级载体档）；`NativeUfs.cpp`
   在 `boot_log_tick(0)` 之后通过 weak import 调用 `dagu_gpu_power_probe_run()`。

---

### 0.1 2026-11-18 补充（干净 down + cycles）

真机跑 `dagu-gpu-power=6,down` 后发现旧 `down` **只 collapse 了 GDSC**，我们把
`gpll0_gpu_vote` / `gmu_clk_src`(root_en=1) / `gpu_cc_cx_gmu_clk` / `gcc_gpu_memnoc_gfx` /
`gcc_ddrss_gpu_axi` / `gpu_cc_ahb_clk` / `gpu_cc_hlos1_vote_gpu_smmu_clk` 全都留在了开着的状态。
本次改成按上电顺序**反向逐步撤除**（11 步，§5.3），并加了 `cycles=N` 重复上电检查粘滞（§5.4）。
所有步骤仍然满足"写前播报 + `dsb` + 回读判读 + 失败只打印不 panic"。

## 1. 交付物与落点

| 文件（`UniXNU-dagu/` 下） | 类型 | 作用 |
|---|---|---|
| `package/A650GmuPower.c` | 新增（复制） | 参考序列本体，逐字节同 refs，未裁剪 |
| `package/A650GmuPower.h` | 新增（复制） | 寄存器表 / `A650GpuIo` / 结果结构 |
| `package/DaguGpuPowerProbe.cpp` | 新增 | 可写窗口映射、日志、boot arg、P2 证据、down |
| `scripts/build-dagu-gpu-power-probe.py` | 新增 | 编两个对象 → 本地 archive → 塞进 `libShengUfs.a` |
| `board.toml` `[kernel] archives` | 改动 | 在 P0 的 `build-dagu-gpu-probe.py` 之后追加 `build-dagu-gpu-power-probe.py` |
| `patches/shengufs-dagu.patch` | 改动 | `boot_log_tick(0)` 之后追加 weak-import 调用（与 P0 同一调用点） |

未改动：

- `UniXNU/`（`git -C UniXNU status --short` 保持干净）；
- `scripts/package.sh`、`patches/xnu/experimental/`；
- `configs/dagu_defconfig`：P0 的 `CONFIG_XNU_DAGU_GPU_PROBE_ARCHIVE` 已存在，本阶段**不新增**
  archive 配置（内核板级 archive 是固定列表，靠 `libShengUfs.a` 搭车）；
- `board.toml` 的 `kernel_args`：**没有**默认带 `dagu-gpu-power`；
- P0 的 `package/DaguGpuProbe.cpp`：一行未改（两个探针分开，只读探针里没有写操作）。

> 命名说明：任务里说的 `A650GmuIo` 在参考头文件中的实际类型名是 **`A650GpuIo`**
> （`A650GmuIo` 是另一份 `A650Gmu.h` 里 GMU 冷启动用的三窗口结构）。本探针实现
> `A650GpuIo` 的 `read32/write32/barrier/delay_us`，与参考序列完全一致，没有另造结构。

---

## 2. 序列步骤表（实际写操作）

窗口基址（字节偏移都相对各自基址）：

| # | 窗口 | 基址 | 大小 |
|---|---|---|---|
| 0 | GCC_GPU | `0x00171000` | `0x1000` |
| 1 | GCC_VOTE | `0x00152000` | `0x1000` |
| 2 | GPUCC | `0x03d90000` | `0x9000` |
| 3 | kgsl-smmu GR0 | `0x03da0000` | `0x10000` |
| 4 | GPU | `0x03d00000` | `0x40000` |
| 5 | GMU | `0x03d6a000` | `0x30000` |
| 6 | RSCC | `0x03de0000` | `0x10000` |

### 2.1 mode 2 —— 只开 GCC GPU AHB

| 动作 | 窗口+偏移 | 绝对地址 | 说明 |
|---|---|---|---|
| 读 4 个 GCC 分支 + PLL vote | `gcc_gpu+0x004/0x00c/0x018/0x028`、`gcc_vote+0x000` | `0x171004…`、`0x152000` | 只读 |
| **条件写** `cfg_ahb \|= ENABLE` | `gcc_gpu+0x004` | `0x00171004` | 仅当 `enable=0` |

**本机实测（P0）** 没有直接打印 `GCC_GPU_CFG_AHB(0x171004)`，但 GPUCC 的
`CC_AHB_CLK(0x3d91078)=0x80000001` 已 `enable=1`，且 P0 能读 kgsl-smmu，说明
`gcc_gpu_cfg_ahb` 在 UEFI/ABL 阶段已经打开。因此 **mode 2 在本机大概率是 no-op（不产生写）**，
它的价值是打印 `cfg_ahb enable=1` 作为前置条件证据。

### 2.2 mode 3 —— 开 CX GDSC + 相关分支

前提：`cfg_ahb enable=1`，否则 `cc=skipped-prereq`。

| 步骤 | 动作 | 偏移 | 绝对地址 | 期望 |
|---|---|---|---|---|
| 1 | 读 CX/GX GDSCR、AHB、SMMU vote、CX_GMU | `0x106c/0x100c/0x1078/0x5000/0x1098` | `0x3d9106c…` | 只读 |
| 2 | **写** `CX_GDSCR &= ~SW_COLLAPSE` | `0x106c` | `0x03d9106c` | `0x00222001 → 0x00222000` |
| 3 | 延时 1 µs，轮询 `CX_GDS_HW_CTRL` 的 `PWR_ON` | `0x1540` | `0x03d91540` | 最多 2 ms |
| 4 | 回读 `CX_GDSCR` | `0x106c` | `0x03d9106c` | 期望 `0x80222001`（`pwr_on=1`） |
| 5 | **条件写** `CC_AHB_CLK \|= ENABLE` | `0x1078` | `0x03d91078` | 本机已 `enable=1` → 不写 |
| 6 | **条件写** `CC_SMMU_VOTE \|= ENABLE` | `0x5000` | `0x03d95000` | 写后轮询 `CLK_OFF` 清 0（≤500 ms） |
| 7 | 读 SMMU `SCR0/ID0/ID1/ID2/GFSR` + SMR/S2CR | `0x000/0x020/…` | `0x3da0000…` | 只读 |
| 8 | GPU 阶段 | —— | —— | `SkippedPrereq`：GX 未上电，参考实现拒绝读 RBBM |

**GX 永远不写**：`gpu_gx_gdsc` 归 GMU 所有，参考实现只读不碰。

### 2.3 mode 6 —— GPLL0 vote + gmu_clk_src 200 MHz + cx_gmu

前提：mode 3 的 `cc=done` 且 `CX_GDSCR.pwr_on=1`，否则 `clocks rc=1 step=1`。

| 步骤 | 动作 | 偏移 | 绝对地址 | 期望 |
|---|---|---|---|---|
| 1 | **写** `GCC_PLL_VOTE \|= (1<<15\|1<<16)` | `gcc_vote+0x000` | `0x00152000` | 读回 `0x00018000` |
| 2a | **写** `GMU_RCGR \|= ROOT_EN` | `0x1120` | `0x03d91120` | 轮询 `ROOT_OFF` 清 0（≤500 µs） |
| 2b | **写** `RCGR+4 = (cfg & ~CLEAR) \| 6<<8 \| 2` | `0x1124` | `0x03d91124` | `src_sel=6`（GPLL0_OUT_MAIN_DIV）、`hid=2`（1.5 分频）→ 200 MHz |
| 2c | **写** `RCGR \|= CMD_UPDATE` | `0x1120` | `0x03d91120` | 轮询 `CMD_UPDATE` 自清（≤500 µs） |
| 2d | **写** `RCGR &= ~ROOT_EN` | `0x1120` | `0x03d91120` | 结束 |
| 3 | **写** `CC_CX_GMU_CLK \|= 0xff<<4` | `0x1098` | `0x03d91098` | wake/sleep 各 0xf |
| 4a | **写** `CC_AHB_CLK \|= ENABLE` | `0x1078` | `0x03d91078` | 已开则不写 |
| 4b | **写** `CC_CX_GMU_CLK \|= ENABLE` | `0x1098` | `0x03d91098` | 轮询 `CLK_OFF` 清 0（≤500 µs） |
| 4c | **写** `CC_CXO_CLK \|= ENABLE` | `0x109c` | `0x03d9109c` | |
| 4d | **写** `GCC_DDRSS_GPU_AXI \|= ENABLE` | `0x154` | `0x00171154` | |
| 4e | **写** `GCC_GPU_MEMNOC_GFX \|= ENABLE` | `0x00c` | `0x0017100c` | |

每个写都会在日志里先出现 `W … old=… new=…`，随后出现 `^ … = 0x… <判读>`。轮询读
（GDSCR hw_ctrl、RCGR、CX_GMU）每个偏移只打印前 3 次，之后每 32 次打印一次，避免 500 次
超时轮询把 1 MiB msgbuf 刷满；挂死时仍能靠"最后打印的偏移"定位。

---

## 3. 寄存器值判读

| 寄存器（窗口内偏移） | 位 | 本机 P0 值 | 判读 |
|---|---|---|---|
| `GPUCC+0x106c` `CX_GDSCR` | bit31 `PWR_ON`，bit0 `SW_COLLAPSE` | `0x00222001` | **CX 关**（`pwr_on=0, sw_collapse=1`） |
| 同上，mode 3 写后 | | 期望 `0x80222001` | `pwr_on=1`，CX 已上电 |
| `GPUCC+0x100c` `GX_GDSCR` | 同上 | `0x00222001` | **GX 关**，归 GMU 所有，本阶段不碰 |
| `GPUCC+0x1078` `CC_AHB_CLK` | bit31 `CLK_OFF`，bit0 `ENABLE` | `0x80000001` | 分支已使能；`clk_off=1` 是硬件门控，**看 `enable` 位** |
| `GPUCC+0x5000` `CC_SMMU_VOTE` | 同上 | P0 未打印 | mode 3 后期望 `clk_off=0, enable=1` |
| `GPUCC+0x1098` `CC_CX_GMU_CLK` | bit31 `CLK_OFF`，bit0 `ENABLE`，wake=`[7:4]`，sleep=`[11:8]` | `0x80004220` | 时钟关、未使能、wake/sleep=2 |
| 同上，mode 6 后 | | 期望 `0x00004ff1` | `clk_off=0, enable=1, wake=0xf, sleep=0xf` |
| `GPUCC+0x1120` `GMU_RCGR` | bit31 `ROOT_OFF`，bit1 `ROOT_EN`，bit0 `CMD_UPDATE` | `0x80000000` | 根时钟关；配置后期望 `0x00000000` |
| `GPUCC+0x1124` `gmu_clk_src_cfg` | src_sel=`[10:8]`，hid=`[4:0]` | 未打印 | 期望 `src_sel=6, hid=2` → GPLL0/1.5 = **200 MHz** |
| `GPUCC+0x100` `PLL1_MODE` | —— | `0` | PLL1 未开；mode 6 走 GPLL0，正常 |
| `GCC_VOTE+0x000` | bit15/bit16 | 未打印 | mode 6 后 `0x00018000` |
| `SMMU+0x020` `ID0` | `[7:0]` NUMSMR | `0x4c017e06` | `num_smr=6`，与 dmesg 一致 |
| `GMU+0x14000` `CM3_SYSRESET` | bit0 | 未测（P0 level 1 未覆盖） | P2 前应为 `1`（CM3 在复位） |
| `GMU+0x14070` `CM3_FW_INIT_RESULT` | —— | 未测 | 未加载固件时应为 0 |
| `GMU+0x14608` `HFI_SFR_ADDR` | —— | 未测 | 期望 `0x06050002`（a650 chip id），能读到即说明 GMU 时钟域活着 |

---

## 4. P2 入口证据（mode 3/6 之后，只读）

顺序固定（最后一行最危险）：

| 顺序 | 窗口+偏移 | 绝对地址 | 意义 |
|---|---|---|---|
| 1 | `gmu+0x14000` | `0x3d7e000` | `CM3_SYSRESET`：1=CM3 在复位 |
| 2 | `gmu+0x14004` | `0x3d7e004` | `CM3_BOOT_CONFIG` |
| 3 | `gmu+0x14070` | `0x3d7e070` | `CM3_FW_INIT_RESULT` |
| 4 | `gmu+0x140b4` | `0x3d7e0b4` | `CM3_CFG` |
| 5 | `gmu+0x14600` | `0x3d7e600` | `HFI_CTRL_STATUS` |
| 6 | `gmu+0x14608` | `0x3d7e608` | `HFI_SFR_ADDR`（chip id） |
| 7 | `gmu+0x14610` | `0x3d7e610` | `HFI_QTBL_INFO` |
| 8 | `gmu+0x14648` | `0x3d7e648` | `GMU2HOST_INTR_INFO` |
| 9 | `gpu+0x00840` | `0x3d00840` | `RBBM_STATUS`（GX 域，最可能挂） |

- mode 2 **不抓**；mode 3 抓之前会打印 "mode 3 leaves gpu_cc_cx_gmu_clk off" 的警告。
- 若 `CX_GDSCR.pwr_on=0`（GDSC 没起来），整组证据**跳过**并打印原因：此时读 GMU 只会白挂一次。
- mode 6 的 GMU 读之前，时钟已由 `A650GmuClocksEnable` 拉起；若 `clocks rc!=0`，证据仍尝试，
  但日志会先给出 `clocks rc=1/2`，判读时先看这一行。

---

## 5. 怎么用

### 5.1 打开（只在需要时）

`board.toml` 的 `[payload] kernel_args` 按需加一项，**不要**提交带它的默认配置：

```toml
kernel_args = ["-v", "serial=3", "native-ufs-root=1", "native-ufs-diagnostics=1",
               "log=1", "msgbuf=1048576", "data-persist=2",
               "dagu-gpu-probe=1",          # 可选：先跑只读 P0
               "dagu-gpu-power=3"]          # 本阶段：2 / 3 / 6
```

改完 `kernel_args` 必须重建 payload + bootimg（AGENTS.md §4.5）：

```bash
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$HOME/Library/Python/3.12/bin:$PATH"
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8
cd /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU
python3 ./unixnu build payload -D ../UniXNU-dagu --out ../UniXNU-dagu/out
# bootimg 由 scripts/build-boot.sh 出；/tmp/dagu-owner-build.sh 会一起做
```

`dagu-gpu-power` 的语法：`<mode>[,down][,cycles=N]`

| 值 | 行为 |
|---|---|
| 缺省 / `0` | 完全不做事（入口在 map 之前 return） |
| `2` | 只开 `gcc_gpu_cfg_ahb`（本机大概率 no-op） |
| `3` | 再开 `gpu_cx_gdsc` + `gpu_cc_ahb`/`smmu_vote` |
| `6` | 再投票 GPLL0、`gmu_clk_src=200 MHz`、`cx_gmu` 等 5 个分支 |
| `,down` | 序列（及 mode 3/6 的证据）跑完后按 §5.3 的顺序**完整反向撤除**（时钟/vote/分支/GDSC） |
| `,cycles=N` | 跑 N 轮「上电→关键回读→down→回读」，N 默认 1、上限 8；`N>1` 自动蕴含 `down` |

例：`dagu-gpu-power=6,down`（单轮上电后干净下电）、
`dagu-gpu-power=6,down,cycles=3`（重复上电 3 次，检查 sticky 状态）。

### 5.2 取日志

Windows 侧（`D:\Users\12189\Desktop\work\deepseek\work-place\work\uinxnu-dagu-3`）：

```powershell
python scripts\bootlog-tools\pull-bootlog.py
python UniXNU-dagu\docs\bootlog-tools\read-sheng-log.py --decode bootlog.bin --out bootlog\
Select-String -Path bootlog\* -Pattern "dagu-gpu-power:"
```

建议顺序：`dagu-gpu-power=2` → `3` → `6`，每级看最后一行再升级。

### 5.3 down：按上电的反向顺序完整撤除

早先的 `down` 只 `SW_COLLAPSE` 了两个 GDSC，实测（2026-11-18 真机）留下了一个**不干净**的状态：
`gpll0_gpu_vote`、`gmu_clk_src`(root_en=1)、`gpu_cc_cx_gmu_clk`、`gcc_gpu_memnoc_gfx`、
`gcc_ddrss_gpu_axi`、`gpu_cc_ahb_clk`、`gpu_cc_hlos1_vote_gpu_smmu_clk` 全都还开着。
现在按 `A650GmuPower.c` 的上电顺序**反过来**逐步撤除，每步都是「先播报 → 写 → `dsb` → 回读判读」：

| 步 | 动作 | 窗口/偏移 | 判据（回读） |
|---|---|---|---|
| 1 | 清 GPLL0 GPU vote（bit15/16） | `gcc_vote +0x000` | `vote` 里 `0x18000` 已清零，其它 client 的位不动 |
| 2 | `gmu_clk_src` root_en=0 | `gpucc +0x1120`（`cmd_rcgr`） | `root_en=0`、`root_off=1` |
| 3 | `gpu_cc_cx_gmu_clk` 分支关 | `gpucc +0x1098` | `enable=0` |
| 4 | `gcc_gpu_memnoc_gfx_clk` 关 | `gcc_gpu +0x00c` | `enable=0` |
| 5 | `gcc_ddrss_gpu_axi_clk` 关 | `gcc_gpu +0x154` | `enable=0` |
| 6 | `gpu_cc_cxo_clk` 关 | `gpucc +0x109c` | `enable=0` |
| 7 | `gpu_cc_ahb_clk` 关 | `gpucc +0x1078` | `enable=0` |
| 8 | `gpu_cc_hlos1_vote_gpu_smmu_clk` 关 | `gpucc +0x5000` | `enable=0` |
| 9 | GX GDSC collapse（仅当 `pwr_on=1`） | `gpucc +0x100c` | `pwr_on=0`（≤2 ms 轮询） |
| 10 | CX GDSC collapse | `gpucc +0x106c` | `pwr_on=0`（≤2 ms 轮询） |
| 11 | `gcc_gpu_cfg_ahb_clk` 关（**最后**） | `gcc_gpu +0x004` | `enable=0` |

两个**不显然但必须**的顺序约束（写进代码注释了）：

- **`gmu_clk_src` 要先于它的子分支 `gpu_cc_cx_gmu_clk` 关**：父时钟停在前，子分支才能停
  （`clk_rcg2` / `clk_branch` 的语义）。
- **`gcc_gpu_cfg_ahb_clk` 必须最后关**：它是 GPU CC 配置通路的门（mode 2 先开它、mode 3 才敢写 GPUCC），
  所以上面每一步 GPUCC 写（包括两个 GDSC 的 collapse）都必须在它还开着的时候完成。

其它约定：

- 每一步都是**幂等**的：已经处于目标状态就只打印 `already off / no vote held`，不写。
- `gpu_cx_gdscr` 等"down 后关键值"是在第 11 步**之前**取的快照：再往后配置通路就关了，
  不能为了打印再去读（`PowerDown()` 直接把快照返回给调用方）。
- 若 P2 证据读挂死，`down` 不会执行（没有机会）；这是明确的取舍：证据优先于 down。

### 5.4 cycles：重复上电检查 sticky 状态

```text
dagu-gpu-power=6,down,cycles=3
```

每轮完整做「上电 → 抓关键回读 → down → 回读」并打印：

```text
dagu-gpu-power: cycle 1/3 begin
...（mode 6 的全部日志）...
dagu-gpu-power: cycle 1/3 up cx_gdscr=0xf8222000 pwr_on=1 gmu_clk_src=0x… cfg=0x00000602 cc_gmu=0x00004ff1 pll_vote=0x0121ed7f cm3_sysreset=1
dagu-gpu-power: down step 1/11 GPLL0 GPU votes (GCC vote page)
dagu-gpu-power: W gcc_vote +0x00000 old=0x0121ed7f new=0x01206d7f
dagu-gpu-power:   ^ gcc_vote +0x00000 = 0x01206d7f gpll0_gpu_vote bit15=0 bit16=0
...
dagu-gpu-power: cycle 1/3 down cx_gdscr=0x00222001 pwr_on=0 gmu_clk_src=0x… cfg=0x… cc_gmu=0x… pll_vote=0x01206d7f cm3_sysreset=1
dagu-gpu-power: cycle 1/3 off cx_pwr_on=0
dagu-gpu-power: cycle 2/3 begin
...
dagu-gpu-power: cycle 2/3 up vs cycle 1: sticky=no
```

`sticky=YES` 说明第二轮上电后的关键值与第一轮不同（vote 计数、RCG 选举、GDSC 握手或
`CM3_SYSRESET` 有粘滞），此时不要继续加码 P2，先把两轮的 `up` 行对比出来。

---

## 6. 风险与"挂死后的最后一行定位"

### 6.1 最可能的挂死点（按概率）

1. **mode 3 的 GMU 证据读**：mode 3 只开 CX，`gpu_cc_cx_gmu_clk` 仍是关的（mode 6 才开）。
   如果 GMU 寄存器块需要 cx_gmu 时钟才能应答，日志会停在
   `dagu-gpu-power: r gmu +0x14000 = `（半行，无换行）。这是 mode 3 最可能挂的一步。
   → 想规避就先跑 `6`（时钟已开再读），或把 mode 3 的证据当成"已知风险"接受。
2. **`RBBM_STATUS`（0x3d00840）**：GX 域，GX 由 GMU 管、本阶段始终 collapse。参考实现自己都
   要求 `cx && gx` 才读。探针按任务要求放在**证据的最后一步**，前面 8 个 GMU 读已经落盘。
3. **GDSC 写/轮询**：写 `CX_GDSCR` 后若不 `pwr_on`，参考实现 2 ms 超时返回，不挂死，只是
   `powered_cx=0`；但写本身若总线不应答，最后一行是 `W gpucc +0x0106c …`。
4. **RCGR 更新**：`ROOT_EN`/`CMD_UPDATE` 都有 500 次轮询上限，不挂死；失败时
   `clocks rc=1 step=2`。
5. **映射失败**：只打印 `map … REFUSED`，不访问总线，不会挂。

### 6.2 最后一行 → 定位表

| 日志最后一行 | 说明 | 处理 |
|---|---|---|
| 某条 `map … REFUSED` 之后没有后续 | 该窗口 map 失败（映射本身不碰总线，通常不是挂死，是函数提前结束） | 看窗口基址/大小是否与 DTS 一致 |
| `W gpucc +0x0106c old=… new=…`（没有下一行 `^`） | 写 CX GDSCR 挂住 | 确认 CX 电源/`cfg_ahb`；降低到 mode 2 |
| `^ gpucc +0x0106c = 0x… pwr_on=0` 后继续但 `powered_cx=0` | GDSC 没起来（非挂死） | 查 `CX_GDS_HW_CTRL`、CX 供电；不要进 mode 6 |
| `r gpucc +0x01540 = `（半行） | 轮询 `CX_GDS_HW_CTRL` 挂住 | 同 GDSC；CX 域未真正上电 |
| `W gpucc +0x05000 …` 后无 `^` | 写 SMMU vote 挂住 | 先确认 CX 已 on |
| `r gpucc +0x01120 = ` / `W gpucc +0x01120 …` 后无 `^` | RCGR 访问挂住 | mode 6 前置条件不满足 |
| `W gcc_vote +0x00000 …` 后无 `^` | GPLL0 vote 写挂住 | 检查 GCC 窗口；mode 6 不应在 CX 关时跑 |
| `r gmu +0x14000 = `（半行） | **mode 3 GMU 证据读挂住**（cx_gmu 未开） | 改用 `dagu-gpu-power=6`，或接受 mode 3 不取证据 |
| `r gpu +0x00840 = `（半行） | **RBBM_STATUS 挂住**（GX 未上电） | 已知风险；P2 需要 GX 上电后再读 |
| `dagu-gpu-power: down step k/11 …` 之后没有任何 `W …` 行 | 卡在第 k 步的**读**（回读旧值） | 该步寄存器所在窗口/时钟有问题，见下表 |
| `W gcc_vote +0x00000 …` 后无 `^` | 第 1 步：清 GPLL0 vote 挂住 | 确认 GCC 窗口可写 |
| `W gpucc +0x01120 …` 后无 `^` | 第 2 步：`gmu_clk_src` root 关闭挂住 | 先确认 CX 仍上电 |
| `W gcc_gpu +0x00004 …` 后无 `^` | 第 11 步：关 `gcc_gpu_cfg_ahb` 挂住（最后一步，之后通常也不会再有访问） | 可接受；说明 down 已走到最后 |
| `dagu-gpu-power: down …` 中其它行 | down 写/轮询 | 说明 CX/GX collapse 路径有问题，记录 `pwr_on` 值 |
| `cycle N/M up vs cycle 1: sticky=YES` | 重复上电出现粘滞状态 | 对比两轮 `up` 行的 `cx_gdscr/gmu_clk_src/cfg/cc_gmu/pll_vote/cm3_sysreset` |
| `dagu-gpu-power: done` | 完整跑完 | 按 §3/§4 判读 |

> 持久化边界：BootLog 写线程每 400 ms 落盘一次（`package/BootLog.cpp`），真挂死时最多丢
> 最后约 400 ms（通常一两行）。半行日志仍在 msgbuf 里，能随下一次落盘带出；若 CPU 连中断一起
> 卡死，写线程也可能停 —— 所以按 `2 → 3 → 6` 逐级加码，别一上来就 mode 6。

### 6.3 其他风险

| 风险 | 处理 |
|---|---|
| 写错寄存器 | 只写参考实现列出的偏移；`W` 行可逐条核对 |
| GX GDSC 归 GMU 所有 | 序列只读 `GX_GDSCR`；down 仅在 `pwr_on=1` 时 collapse |
| mode 6 在 CX 关时跑 | 参考实现直接 `failed=1 step=1` 返回，不写 |
| 探针 archive 没被链接 | 构建脚本校验 `_dagu_gpu_power_probe_run`/`_A650GpuBringup` 在载体档里 |
| 两个探针互相影响 | 独立入口；P0 源码未改；同时开时先 P0 只读、后 P1a 写 |

---

## 7. 构建与证据

### 7.1 构建方式

`/tmp/dagu-owner-build.sh`（= `unixnu defconfig` + `build kernel` + `build-boot.sh`），
单次约 5–6 分钟。`board.toml` 的 archives 顺序保证：

```
component:ShengUfs → build-sheng-ufs-dagu.py → build-dagu-gpu-probe.py
                   → build-dagu-gpu-power-probe.py → …
```

新脚本做的事：

1. 从 `build/xnu/ios-obj/.../IOPlatformExpert.cpo.json` 重建 clang 命令；
2. `A650GmuPower.c` 以 **C** 编译（`-xc`，去掉 C++ 专属 flag；参考代码是 C99，
   含 compound literal，不能按 C++ 编）；
3. `DaguGpuPowerProbe.cpp` 以 C++ 编译（与 P0/驱动相同的 flag 集）；
4. 两个对象都做 `llvm-objcopy --remove-section=__DATA,__mod_init_func`，
   若出现 `__GLOBAL__sub_I_*` 局部符号则 `--globalize-symbol`；
5. `ar rcs build/dagu-gpu-power-probe/libDaguGpuPowerProbe.a`；
6. `ar r build/sheng-ufs/libShengUfs.a` 加入两个成员，并 `nm -g` 校验符号。

### 7.2 编译证据（实测）

命令：`bash /tmp/dagu-owner-build.sh`（= `defconfig` + `build kernel` + `build payload` + `bootimg`，Mac 主机）。

| 项 | 值 |
|---|---|
| 结果 | `KERNEL_RC_TRY1=0`，`=== done Wed Nov 18 15:58 CST 2026 ===`，无 `BOOTCHAIN_FAILED` |
| 内核（P0 基线） | `d15434866cda23cfc2d08a3bc32a99514da1fcea11bfb7da1d2b484cc52dbb1f` |
| 内核（P1a 首次落地） | `06b71361aa116a7c0881f9c6335086c8eefacf309686eb7962706dfd99d6009b` |
| 内核（**本次：干净 down + cycles，与 P2a 同一镜像**） | **`c29234d843a0b9cbf7d8cbab4d3d9db26d15ad20a442ec79110796c752bd6f62`** |
| `kernel.macho` | 127,512,576 B，mtime `2026-11-18 15:58` |
| payload | `080b5ddb30b29f4ad42003b5e1eb53de1373517585e201f2451d60def1f95dfa` |
| boot image | `cb9208bd10cb60ef27920733ad845c6cb9a8b520b977e5e78c13fd6ac17e60c3` |
| C 编译日志 | `build/dagu-gpu-power-probe/A650GmuPower-compile.log` **0 字节**（本次把 `-fapple-kext` 也列入 `CXX_ONLY`，clang 的 `ignoring -fapple-kext` 提示不再出现） |
| C++ 编译日志 | `build/dagu-gpu-power-probe/DaguGpuPowerProbe-compile.log` **0 字节**（`-Wall -Wextra -Werror` 通过） |
| 可复现性 | 只改构建脚本（去掉 C 编译的 C++-only flag）后重建，`kernel.macho` **哈希与上一次完全相同**（`c29234d8…`），`ZERO_AR_DATE=1` 下产物是确定性的 |

**"字符串里能看到探针打印"**（编进内核的最直接证据）：

```text
$ strings -a kernel/kernel.macho | grep -c "dagu-gpu-power:"
43
$ strings -a kernel/kernel.macho | grep "dagu-gpu-power:" | head -6
dagu-gpu-power: unsupported mode=%u; expected 2, 3 or 6. Not running
dagu-gpu-power: probe start mode=%u down=%u cycles=%u (WRITE ENABLED)
dagu-gpu-power: sequence: m2 gcc_gpu_cfg_ahb; m3 gpu_cx_gdsc + gpu_cc_ahb/smmu_vote; m6 GPLL0 votes + gmu_clk_src 200MHz + cx_gmu
dagu-gpu-power: map %-8s @0x%llx bytes=0x%05x ok (rw, cache-inhibited)
dagu-gpu-power: map %-8s @0x%llx bytes=0x%05x REFUSED
dagu-gpu-power: mode 6: GMU clock bring-up (GPLL0 votes, gmu_clk_src 200MHz, cx_gmu)
```

**符号**（内核里能找到入口和参考序列的函数）：

```text
$ xcrun nm -g kernel/kernel.macho | grep -E "dagu_gpu_power_probe_run"
fffffff00bfa2d2c S _dagu_gpu_power_probe_run
```

**载体档链路**（两个对象确实进的是内核 `-force_load` 的那个库）：

```text
$ xcrun ar t tree/build/sheng-ufs/libShengUfs.a | grep -E "DaguGpuPowerProbe|A650GmuPower"
A650GmuPower.o
DaguGpuPowerProbe.o
$ xcrun nm -g tree/build/sheng-ufs/libShengUfs.a | grep -E "_dagu_gpu_power_probe_run|_A650GpuBringup|_A650GmuClocksEnable"
                 U _dagu_gpu_power_probe_run    <-- NativeUfs.o 的 weak 引用
0000000000000b54 T _A650GmuClocksEnable
00000000000002b0 T _A650GpuBringup
                 U _A650GmuClocksEnable          <-- DaguGpuPowerProbe.o 的引用
                 U _A650GpuBringup
0000000000000000 T _dagu_gpu_power_probe_run     <-- DaguGpuPowerProbe.o 的定义
```

**默认关闭**：payload 里的 `kernel_args` 没有 `dagu-gpu-power`（只有 P0 的 `dagu-gpu-probe=1`）：

```text
payload.json kernel_args = -v serial=3 native-ufs-root=1 native-ufs-diagnostics=1 log=1 msgbuf=1048576 data-persist=2 dagu-gpu-probe=1
```

**与官方仓库隔离**：`git -C UniXNU status --short` 只有两个改动前就存在的未跟踪子模块目录
（`drivers/DarwinBoot`、`kits/VerifiedRoot`）。设备仓库状态：

```text
 M board.toml
 M patches/shengufs-dagu.patch
 m drivers/ShengUfs          <-- 构建时应用 shengufs-dagu.patch（含 P1a 调用）后的正常状态
?? package/A650GmuPower.c
?? package/A650GmuPower.h
?? package/DaguGpuPowerProbe.cpp
?? scripts/build-dagu-gpu-power-probe.py
```

**参考实现未被改动**（`package/` 副本与 refs 逐字节一致）：

```text
4fa9c7fc3065f4ed7e7d909b5a8d20c6fcc6df39990e1ccf643a3c453570f710  package/A650GmuPower.c
1ca7e0162a82c07fbae5184cbdff67144f7ec306c1dc4494150e296c21a4e3ca  package/A650GmuPower.h
```

---

## 8. 下一步 P2 判据

P1a 通过（可以进 P2 = GMU 冷启动/HFI）的最低判据：

1. `dagu-gpu-power=6` 跑完，日志有 `clocks rc=0 step=5 failed=0`；
2. summary 里 `cc=done powered_cx=1 powered_clocks=1 io_error=0 clocks_ok=1`；
3. `CX_GDSCR pwr_on=1`（`0x80222001` 量级）、`GX_GDSCR` 仍 `pwr_on=0`（正常，GMU 还没接管）；
4. `GMU_RCGR` 的 `ROOT_OFF=0`，`gmu_clk_src_cfg src_sel=6 hid=2`（200 MHz），
   `GCC_PLL_VOTE bit15=1 bit16=1`；
5. `CC_CX_GMU_CLK clk_off=0 enable=1 wake=0xf sleep=0xf`；
6. P2 证据里 `HFI_SFR_ADDR = 0x06050002` 且 `CM3_SYSRESET` 可读（值 1 或 0 都记录，
   P2 会自己释放复位）；
7. `RBBM_STATUS` 若挂住不影响 P2（GX 要等 GMU 的 GX 投票），但要记录"挂住"这一事实。

若第 6 条读不到（全 0xffffffff 或挂死），说明 GMU 寄存器块还没被时钟/电源真正带起来，
P2 不能开始，应先回到 P1a 调整 mode 6 的时钟分支（`CC_CXO_CLK`、`gpu_cc_ahb_clk`、
`gcc_gpu_memnoc_gfx`/`gcc_ddrss_gpu_axi`）或核对 CX GDSC 的 `gds_hw_ctrl` 轮询。

---

## 9. 与 P0 的边界（再次强调）

| | P0 | P1a |
|---|---|---|
| 文件 | `package/DaguGpuProbe.cpp` | `package/DaguGpuPowerProbe.cpp` + `A650GmuPower.{c,h}` |
| 映射 | 只读优先 | **可写**，`kIOMapInhibitCache` |
| 写操作 | 无 | 仅参考序列列出的偏移 |
| boot arg | `dagu-gpu-probe=<level>` | `dagu-gpu-power=<mode>[,down]` |
| 默认 | 关 | 关（kernel_args 未加） |
| 调用点 | `boot_log_tick(0)` 之后 weak import | 同一处，后一个 weak import |

两个探针可以同时开：P0 先跑（只读），P1a 后跑（写）；也可以只开 P1a（P0 入口 level 0 立即返回）。

---

## 10. 未 commit / 未 push

按 AGENTS.md §3.2：本地改动**未 commit、未 push**，等 review。改动清单：

```
 M UniXNU-dagu/board.toml
 M UniXNU-dagu/patches/shengufs-dagu.patch
?? UniXNU-dagu/package/A650GmuPower.c
?? UniXNU-dagu/package/A650GmuPower.h
?? UniXNU-dagu/package/DaguGpuPowerProbe.cpp
?? UniXNU-dagu/scripts/build-dagu-gpu-power-probe.py
```

`UniXNU/` 保持零修改。

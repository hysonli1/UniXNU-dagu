# UniXNU-sm8250-common 分析报告

> 参考项目：`mirror/refs/UniXNU-sm8250-common`
> 上游：https://github.com/FFT-infra/UniXNU-sm8250-common
> 分析日期：2026-11-21
> 状态：**完成**（逐块落盘，全部结论带 `文件:行号`）

---

## 0. TL;DR（先给结论）

**这个项目实现了 A650 GMU 冷启动。** 不是"可能有"，是 `kits/Sm8250Platform/A650Gmu.c` 里
有 416 行 RSC/PDC 设置 + 固件加载 + boot 寄存器 + HFI 启动，`A650GmuPower.c` 有 441 行
AOP command-DB 解析 + CX 上电 + GPU 时钟。README 明确写：

> `kits/Sm8250Platform/` — Adreno 650 GMU cold start (`A650Gmu*`) and the CX power,
> GPU clock and AOP command-DB layer it needs (`A650GmuPower*`)

> It follows Linux v6.6 `a6xx_gmu.c` for the a650 family, **not the A740 sequence used by
> `Sm8550Platform`; the two generations have different register layouts and HFI tables and are
> not interchangeable.**

这是与我们处境**完全对口**的参考实现：官方 GPU 栈只支持 A740，而这个 kit 正是为
SM8250+A650 单独写的、绕过 A740 路径的实现。

（逐节展开，第 8 节为 `tsb` 问题的直接结论；第 9 节为价值排序）

### 对「读 `tsb` 死机」的直接回答

**不能。** 全仓库 `tsb` / `RBBM_SECVID` / `mmu.secured` / `CBAR` / `TSBR` / `SCTLR`
**均 0 命中**。SMMU 代码只读 **global space 0**（`A650GmuPower.c:258-286`），
且 `A650Gmu.h:9-10` 明确把 **SMMU 上下文**划给调用方：
"No clock, power, **SMMU** or GX action happens here: the caller has ... the GMU's own
SMMU context mapping the four memory regions."

**但它给了 3 条可立即执行的实验线索**（第 8.2 节）：
1. 读 `SPTPRAC_PWR_CLK_STATUS`（绝对 `0x3d7e340`）的 **bit6/bit7** ——
   kit 判 GX 上电用这个，**不是** GDSCR 的 `PWR_ON(bit31)`。两者不必然一致。
2. 用 `RBBM_STATUS`（绝对 `0x3d00840`）做 GX 空间可达性探针。
3. 复核 GX 上电路径：kit 说 **"GX is never touched: the GMU owns it"**
   （`A650GmuPower.c:196`）—— 若我们在手动开 GX GDSCR，与 Linux 相反。

---

## 1. 项目结构总览

上游 `https://github.com/FFT-infra/UniXNU-sm8250-common`，本地 checkout
`HEAD = a67a9bf`（`2026-11-07 22:51:10 +0800`，"chore: bring the parked USB nodes onto main"）。

提交历史（`git log --oneline`，7 条）：

```
a67a9bf chore: bring the parked USB nodes onto main
52bab45 gmu: the HFI 30 vote alone, and the status that says which half failed
913e9d3 dts: park the two USB nodes disabled until A-3 names the personality
166235e docs: the series row describes the two patches it actually carries
a6e7e36 xnu: apply the two patches secondary CPUs need on this SoC
26fd784 sm8250: add the Adreno 650 GMU platform kit and the GPU device tree nodes
6bb9b02 sm8250: add shared SoC description, DTSI and config fragment
```

`52bab45` 就是第 2.2 节记的那个「HFI vote 与 OOB 握手分离」的修复 —— 说明这套代码是
**在实际设备上调试出来的**，不是纸上设计。

文件构成（48 个文件 = 40 个 `.git/` + 8 个实体文件 + `.codegraph/`）：

| 路径 | 大小 | 角色 |
|---|---|---|
| `soc.toml` | 7 行 | SoC 元信息 + 组件选择；`source_repository` 仅作**溯源标注** |
| `configs/sm8250.config` | 3 行 | 内核 config fragment，**GPU 是关的** |
| `dts/sm8250.dtsi` | 167 行 | CPU/GIC/UFS/**GPU/GMU/SMMU**/USB/QUPv3 寄存器范围 |
| `kits/Sm8250Platform/` | 9 文件 2182 行 | **A650 GMU 冷启动 + CX 上电 + 时钟 + AOP cmd-db** |
| `patches/xnu/` | 2 补丁 145 行 | 仅 SMP（MPIDR Affinity1 + E/P cluster） |
| `README.md` / `AGENTS.md` / `LICENSE` | — | 文档（README 信息密度很高，逐文件说明 kit 每个文件的职责） |

**一句话定位**：这是一个「SoC 共用层」仓库 —— 官方文档（`AGENTS.md:3-8`）说得很清楚，
它只拥有"每个板子共享"的东西，**板级接线、内存图、分区几何、组件选择都在设备仓库**。
所以 `A650Gmu*` 是**纯操作库**（不碰板级策略），这正是它能被我们复用的前提。


## 2. `kits/Sm8250Platform/` 逐文件职责（**本项目核心价值**）

### 2.0 文件清单

| 文件 | 行数 | 职责 |
|---|---|---|
| `A650Gmu.h` | 99 | 公开 API：`A650GmuIo`/`A650GmuConfig`/`A650GmuDevice`/`A650GmuResult`，三个入口 `A650GmuLoadAndStartHfi` / `A650GmuColdStart` / `A650GmuPowerGx` / `A650GmuSetFreq` / `A650GmuBuildStartup` |
| `A650Gmu.c` | 416 | **GMU 冷启动主体**：7 个 phase（RSC/PDC → FAL → 固件加载 → boot 寄存器 → release → HFI start），加 GX 上电、变频、HFI 表构造 |
| `A650GmuRegions.h` | 38 | 区域表构造声明 |
| `A650GmuRegions.c` | 91 | 从 `a650_gmu.bin` 头部解析 type-1 区域声明，排序 + **裁掉 4 字节重叠** |
| `A650GmuPower.h` | 213 | **寄存器表**：7 个 MMIO 窗口 + GCC/GPUCC/SMMU/RBBM 偏移，每个带来源 |
| `A650GmuPower.c` | 441 | AOP command-DB 解析 + CX 上电（mode 2/3）+ GMU 时钟 200 MHz（mode 6） |
| `A650GmuTests.c` | 237 | 主机测试 |
| `A650GmuPowerTests.c` | 477 | 主机测试 |
| `A650GmuRegionsTests.c` | 131 | 主机测试 |

### 2.1 `A650Gmu.h` —— 接口与**边界声明**（关键）

头注释 `A650Gmu.h:2-10` 一行一句都是干货：

- `:2-3` 来源链：**"pipa's Adreno 650 GMU cold start, after UniXNU-sheng's ShengGmu.c (Adreno 740),
  in the order of Linux v6.6 `a6xx_gmu.c` for the a650 family"**
- `:3-6` 严格按 Linux a650 顺序：`a6xx_gmu_rpmh_init`（GPU RSC，PDC 序列归 AOP 只管启动）
  → `a6xx_rpmh_stop` → `a6xx_gmu_resume` 冷路径（`a6xx_gmu_fw_start`：FAL 接口、寄存器保留、
  RSC 唤醒、固件块进 ITCM/DTCM/icache 区、boot 寄存器、`a6xx_gmu_power_config`、
  `a6xx_gmu_start`、`a6xx_gmu_hfi_start`）→ `a6xx_hfi_start`
- `:7-8` 寄存器偏移来源：`a6xx_gmu.xml.h` + `a6xx.xml.h`（PDC 块），相对
  **GMU `0x3d6a000` / RSCC `0x3de0000` / PDC `0xb290000`**
- **`:9-10` 边界声明（极重要）**：
  > "**No clock, power, SMMU or GX action happens here**: the caller has CX on, the GMU clocks
  > running and **the GMU's own SMMU context mapping the four memory regions**."

  即：**SMMU 上下文（`tsb` 所在的 context bank）不在这份代码里，由调用方负责。**

其它结构要点：

| 项 | 值 | 行 |
|---|---|---|
| chip id | `A650_GMU_CHIP_ID 0x06050002`（"DTS qcom,chipid"） | :21 |
| 三窗口 | `A650GmuCore/A650GmuRscc/A650GmuPdc` = `A650GmuWindows` 3 | :17 |
| 窗口大小 | core `0x30000`、rscc `0x10000`、pdc `0x10000` | :18-20 |
| 四块内存 | icache / dummy / log / hfi | :43 |
| 四块内存 IOVA | icache `0x4000`、dummy `0x60000000`、log/hfi 任意 | :37-38, :43 |
| 轮询预算 | "polls of 100 us, each poll also stopped at 10 ms" | :44 |
| 状态集 | `A650GmuSuccess/Argument/Firmware/Busy/IoError/StateMismatch/Timeout/ClockError/Poisoned/Fault/ProtocolError` | :22-25 |
| poison 语义 | "One attempt per device; any failure after the first write puts the GMU back in reset and poisons the device" | :59-60 |

### 2.2 `A650Gmu.c` —— GMU 冷启动 7 个 phase

**寄存器枚举**（`A650Gmu.c:6-19`，全部是 **dword 偏移**，相对 GMU 块 `0x3d6a000`）：

| 宏 | dword | 字节偏移 | 用途 |
|---|---|---|---|
| `GMU_CM3_ITCM_START` | `0x0c00` | `0x3000` | ITCM 写入口 |
| `GMU_CM3_DTCM_START` | `0x1c00` | `0x7000` | DTCM 写入口 |
| `GMU_ICACHE_CONFIG` | `0x4c00` | `0x13000` | |
| `GMU_SYS_BUS_CONFIG` | `0x4c0f` | | |
| `GMU_CM3_SYSRESET` | `0x5000` | `0x14000` | 复位（1=held, 0=release） |
| `GMU_CM3_BOOT_CONFIG` | `0x5001` | | 写 2 |
| `GMU_CM3_FW_INIT_RESULT` | `0x501c` | | 固件就绪握手 |
| `GMU_CM3_CFG` | `0x502d` | | 写 `0x4052` |
| `GMU_RPMH_CTRL` | `0x50e8` | | vote 使能 |
| `GMU_CX_FAL_INTF` / `FALNEXT_INTF` | `0x50f0` / `0x50f1` | | FAL 接口 |
| `GMU_PWR_COL_CP_MSG` / `RESP` | `0x5100` / `0x5101` | | log 区 |
| `GMU_HFI_CTRL_STATUS` | `0x5180` | | HFI 就绪 |
| `GMU_HFI_QTBL_ADDR/INFO` | `0x5185` / `0x5184` | | HFI 队列表 |
| `GMU_HFI_CTRL_INIT` | `0x5186` | | 写 1 启动 HFI |
| `GMU_GMU2HOST_INTR_CLR/INFO/MASK` | `0x5191` / `0x5192` / `0x5193` | | GMU→HLOS 中断 |
| `GMU_HOST2GMU_INTR_SET` | `0x5194` | | HLOS→GMU 中断 |
| `GMU_GENERAL_7` | `0x51cc` | | |
| `GMU_AO_HOST_INTERRUPT_CLR/STATUS/MASK` | `0x9304` / `0x9305` / `0x9306` | `0x24c10`+ | always-on 中断 |
| `GMU_RSCC_CONTROL_REQ` / `ACK` | `0x9307` / `0x9308` | | RSCC 握手 |
| `GMU_AHB_FENCE_RANGE_0` | `0x9311` | | AHB fence |
| **`GMU_SPTPRAC_PWR_CLK_STATUS`** | **`0x50d0`** | **`0x14340`** | **GX 是否上电（判定 GX_HM_GDSC_POWER_OFF/GX_HM_CLK_OFF）** |

RSCC 块（`A650Gmu.c:21-27`，dword，相对 `0x3de0000`）：`RSCC_RSC_STATUS0_DRV0 0x004`、
`RSCC_PDC_SEQ_START_ADDR 0x008`、`RSCC_PDC_MATCH_VALUE_LO/HI 0x009/0x00a`、
`RSCC_PDC_SLAVE_ID_DRV0 0x00b`、`RSCC_HIDDEN_TCS_CMD0_ADDR/DATA 0x00d/0x00e`、
`RSCC_OVERRIDE_START_ADDR 0x100`、`RSCC_SEQ_BUSY_DRV0 0x101`、`RSCC_SEQ_MEM_0_DRV0 0x180`。
PDC 块（相对 `0xb290000`）：`PDC_GPU_ENABLE_PDC 0x1140`、`PDC_GPU_SEQ_START_ADDR 0x1148`。

**7 个 phase**（`A650GmuLoadAndStartHfi`，`A650Gmu.c:128-272`）：

| Phase | 行 | 动作 |
|---|---|---|
| 1 | :140-149 | **只读前置检查**：`GMU_CM3_SYSRESET == 1`（复位保持中）、`RSCC_SEQ_BUSY_DRV0 == 0`、`GMU_HFI_CTRL_STATUS & 1 == 0`（无残留 HFI 就绪）。不满足则 `Busy`/`StateMismatch`，**一个字节都不写** |
| 2 | :150-184 | 清 AO/GMU2HOST 中断 + 关 AO mask（只留 `AO_FATAL 0x29`）→ `check_faults` → **RSC 表 16 条写**（含 a650 RSC 序列器微码 `0xeaaae5a0/…` 5 个字）→ `a6xx_rpmh_stop`（Linux 此处超时也继续，这里同样继续，:177） |
| 3 | :185-193 | FAL：`FALNEXT_INTF=1`、`FAL_INTF=1`、`GENERAL_7=1`、`RSCC_CONTROL_REQ=1<<1` → 轮询 `RSCC_CONTROL_ACK` bit1 → 轮询 `RSCC_SEQ_BUSY_DRV0==0` → `RSCC_CONTROL_REQ=0` |
| 4 | :194-223 | **固件加载**：先清零 icache/dummy/log 三块 CPU 内存 → `AdrenoHfiInitializeStopped` → 按 `AdrenoFirmwarePlanGmu` 规划的 block 写入（ITCM/DTCM 走寄存器，icache/dummy 走内存）→ **逐字回读校验** |
| 5 | :224-244 | **boot 寄存器 12 个**，每个写后回读校验；再读改写 `GMU_RPMH_CTRL \|= 0x00000f11` 并校验 |
| 6 | :245-259 | `a6xx_gmu_start`：从 `DTCM+0xff8` 读固件版本 → 按版本选 ready 值（`<=0x20010004` 用 `0xbabeface` 全掩码，否则 `0x100`/`0x1ff`）→ `SYSRESET=1`、`PWR_COL_CP_RESP=0`、`SYSRESET=0` → 轮询 `FW_INIT_RESULT` |
| 7 | :260-268 | `a6xx_gmu_hfi_start`：`HFI_CTRL_INIT=1` → 轮询 `HFI_CTRL_STATUS` bit0 |
| — | :269-271 | 任何失败：`reset_after_failure` → 写 `SYSRESET=1` 回读确认 → **poison** |

**boot 寄存器 12 条**（`A650Gmu.c:229-233`）：

```
CM3_FW_INIT_RESULT=0, CM3_BOOT_CONFIG=2, HFI_QTBL_ADDR=hfi.iova, HFI_QTBL_INFO=1,
AHB_FENCE_RANGE_0=FENCE_RANGE, CM3_CFG=0x4052, HFI_SFR_ADDR=chipid,
PWR_COL_CP_MSG=log.iova|(log.bytes/4096-1), SYS_BUS_CONFIG=1,
ICACHE_CONFIG=1, DCACHE_CONFIG=1, PWR_COL_INTER_FRAME_CTRL=0x9c40400
```

常量：`RPMH_CTRL_VOTES 0x00000f11`（:32）、
`FENCE_RANGE ((1u<<31)|(0xau<<18)|0xa0u)`（:33）、`ITCM_BASE 0`、
`DTCM_BASE 0x10004000`、`TCM_BYTES 0x4000`、`ICACHE_IOVA 0x4000`、
`DUMMY_IOVA 0x60000000`（:34-38）。
chip id 变换（:228）：`(chip_id & 0xffff0000) | ((chip_id<<4)&0xf000) | ((chip_id<<8)&0x0f00)`
—— 即 `0x06050002` → **`0x06052` 形态**（major:minor:patch 拆四位）。

**GX 上电**（`A650GmuPowerGx`，`A650Gmu.c:354-379`）：

1. 先读 `SPTPRAC_PWR_CLK_STATUS`（:362）
2. 发 **HFI message 30**（`GX_BW_PERF_VOTE`），payload `{1, perf_index, ddr_vote}`，
   ack_type=1 阻塞（:363-365）
3. 写 `HOST2GMU_INTR_SET = 1<<30`（`OOB_GPU_SET_REQUEST`）（:367）
4. 轮询 `GMU2HOST_INTR_INFO` 的 **bit 31**（`OOB_GPU_SET_ACK`），最多 100 次 ×100 us（:369-373）
5. 清 `GMU2HOST_INTR_CLR = 1<<31`，再读 `SPTPRAC_PWR_CLK_STATUS`（:374-375）
6. **GX on 判据**：`!(gx_after & 0xc0)` —— `0xc0` = `GX_HM_GDSC_POWER_OFF`(bit6) |
   `GX_HM_CLK_OFF`(bit7)（:324, :376）

> **:334-338 有一段极有价值的踩坑记录**：早期 `A650GmuPowerGx` 把"变频"和"上电"捆在一起，
> 第二次 vote 时 GMU 接受了 HFI 消息（`hfi=0`）但没有任何东西会抬 OOB ack，
> 于是等满 100 次超时（`oob=101`），**频率永远停在 level 7**。修法：拆出
> `A650GmuSetFreq`（只发 HFI vote，不碰 OOB，:339-352）。这条"HFI 成功但 OOB 无 ack"
> 的症状与我们在 fence/OOB 上遇到的现象形态一致，值得对照。

**HFI 表构造**（`A650GmuBuildStartup`，`A650Gmu.c:381-416`）：

- GPU 8 档（:386）：`0 / 305 / 400 / 441.6 / 490 / 525 / 587 / 670 MHz`，
  对应 RPMh level（:387）`0 / 64 / 128 / 144 / 192 / 224 / 256 / 320`
  —— 注释说来自 DTS `gpu-opp-table_v2`（`opp-hz` + `opp-microvolt` = RPMh level）
- GMU 2 档（:388-389）：`0 / 200 MHz` @ `MIN_SVS = 48`
- 带宽表：`a650_build_bw_table` 单个 "off" 档；`A650GmuDdrVote` 非零时加第二档
  （:399-409），BCM 地址**从 command-db 取**而不是用 Linux 常量
- `:92-93` 注明：`MC0/SH0/ACV` 与 Linux 常量一致，**`CN0` 在本平板上是 `0x50074`，
  而 Linux 写 `0x500a4`** —— 这是"不要盲抄 Linux 常量"的实证

### 2.3 `A650GmuRegions.c/.h` —— 固件区域裁剪

`A650GmuRegions.h:3-12` 记录了一个具体 bug：

> `a650_gmu.bin` 开头一串 type-1 记录，其 `value` 是区域长度。**两条声明的长度重叠 4 字节**：
> `0x10004000 + 0x3fe0 = 0x10007fe0` 越过下一区域的 `0x10007fdc`。
> `AdrenoFirmwarePlanGmu` 拒绝重叠区域，所以表必须**构造**而非照抄。
> 实际 payload 不重叠（`0x10004000 + 0xec0 = 0x10004ec0`，远低于 `0x10007fdc`），
> 声明长度比数据宽，**裁掉不碰固件一个字节**。

`:11` 还点名："This is what the A650 GMU cold start needs on alioth; PLAN.md records the
overlap as an open blocker, and this closes it." —— 说明这套东西**在设计目标设备上已闭环**。

### 2.4 `A650GmuPower.c` —— CX 上电 / 时钟 / AOP command-DB

- **mode 1**（`:9`）：只读 GCC、GPUCC、SMMU、GPU `RBBM_STATUS`，**不写**
- **mode 2**（`:10`）：只开 `gcc_gpu_cfg_ahb_clk`（单 branch，不带电源）
- **mode 3**（`:11-12`）：`gdsc_enable(gpu_cx_gdsc)`（VOTABLE + `gds_hw_ctrl`）→ 再开
  `gpu_cc_ahb_clk` 和 `gpu_cc_hlos1_vote_gpu_smmu_clk` 两个 branch
- **mode 6**（`:13-14`）：GPLL0 GPU votes → `gpu_cc_gmu_clk_src` 200 MHz
  （`P_GPLL0_OUT_MAIN_DIV` / hid 2 → 1.5 分频）→ `gpu_cc_cx_gmu_clk` 的 wake/sleep
  字段写 `0xf` → 五个 branch
- **AOP command-DB**（`:9-23`）：完整 layout 注释 —— magic `0x0c0330db`（:105）、
  8 个 slave 记录各 16 字节、data 区 `144` 起、每条目 24 字节、
  `aux` 数据在 `144 + data_offset + offset`。要的 8 个名字（`:37-39`）：
  `gfx.lvl / mx.lvl / cx.lvl / gmxc.lvl / SH0 / MC0 / ACV / CN0`
- `:42` "An entry id is eight bytes, zero padded, so a name matches only when every byte
  agrees through the name's terminator. **A prefix does not match.**" —— 精确匹配口径

**SMMU 部分（`:258-286`）—— 见第 8 节，这是回答 `tsb` 问题的关键证据。**


## 3. `patches/xnu/` —— **与 GPU/display/SMMU 全部无关**

`patches/xnu/series`（3 行，`series:1-3`）：

```
# SoC patch paths, one per line in application order.
native-smp-secondary.patch
native-smp-type-clusters.patch
```

只有两个补丁，**都是 SMP/调度器**：

### 3.1 `native-smp-secondary.patch`（24 行）

| Hunk | 目标文件 | 作用 | 行 |
|---|---|---|---|
| 1 | `pexpert/pexpert/arm64/board_config.h` | `MAX_CPUS 4 → 8` | :7-8 |
| 2 | `osfmk/arm64/start.s` | `#if HAS_CLUSTER` → `#if HAS_CLUSTER \|\| defined(BCM2837)`，让 CPU 号取自 **MPIDR Affinity0**（`and x0, x15, #0xFFFF`） | :18-24 |

注释写明：kona 的核心号在 Affinity1，需要 8 CPU（`:8`, `:21`）。
**纯 CPU 拓扑，无 GPU/display/SMMU。**

### 3.2 `native-smp-type-clusters.patch`（121 行）

| Hunk | 目标文件 | 作用 | 行 |
|---|---|---|---|
| 1 | `pexpert/.../board_config.h` | `MAX_CPU_CLUSTERS 1 → 2`、`__ARM_AMP__ 1`，让带 `unixnu,cluster-type = "E"/"P"` 的 DT 生成两个 processor set + Edge 调度器 | :9-18 |
| 2 | `osfmk/kern/sched_clutch.c` | 新增 `sched_edge_default_preferred_cluster[]`；`sched_clutch_bucket_group_init` 在无 CLPC 时按 bucket 选默认 preferred cluster | :30-58 |
| 3 | `osfmk/kern/sched_clutch.c` | `sched_edge_cpu_init_completed` 里找首个 E / 首个 P cluster，`SHARE_UT`/`SHARE_BG` 归 E，其余归 P，再调 `thread_group_set_default_preferred_clusters()` | :62-91 |
| 4 | `osfmk/kern/thread_group.c` | 新增 `thread_group_set_default_preferred_clusters()`，遍历所有 tg 迁移 runnable 线程 | :102-117 |

问题描述（`:32-38`）：没有 CLPC 时每个 bucket group 都偏向 boot cluster(pset0)，
若 boot cluster 是 E cluster，默认边（无 E→P 迁移/steal）会让**所有线程都留在 P 核外**。

**结论：`patches/xnu/` 里没有 GPU、没有 display、没有 SMMU 补丁。** 只有 2 个 SMP 补丁。

---

## 4. `configs/sm8250.config` —— **只有 3 行，且 GPU 是关的**

全文（`configs/sm8250.config:1-3`）：

```
# Shared SM8250 kernel configuration. The device defconfig is applied after this fragment.
# The A650 GPU path is not provided by any catalog component yet.
# CONFIG_XNU_NATIVE_ADRENO is not set
```

**这是第 4 问最重要的一条**：

- **没有任何 `CONFIG_XNU_NATIVE_*` 被打开**，唯一被点名的 `CONFIG_XNU_NATIVE_ADRENO`
  是 **`is not set`**（注释掉的关闭状态）
- **没有 `NATIVE_LEGACY_DISPLAY`** —— 未包含
- **没有任何 SMMU 相关 CONFIG** —— 未包含
- 注释原话：**"The A650 GPU path is not provided by any catalog component yet."**
  即：`A650Gmu*` kit **存在且主机测试通过，但未被接成可启动的 catalog 组件**。

> 这一点直接影响价值判断：kit 是**参考实现/源码资产**，不是一个"开箱即用"的集成方案。
> 我们若要复用，得自己把它接进组件目录 + 板级驱动 + 补丁序列。


## 5. `dts/sm8250.dtsi` —— GPU/GMU/SMMU 节点（**高价值**）

来源声明：`dts/sm8250.dtsi:4-7` — "Register ranges and compatible strings come from
`arch/arm64/boot/dts/qcom/sm8250.dtsi` at revision `5b0764a...` of torvalds/linux"。

### 5.1 `gpu@3d00000`（`dts/sm8250.dtsi:71-78`）

```dts
gpu: gpu@3d00000 {
    compatible = "qcom,adreno-650.2", "qcom,adreno";
    reg = <0 0x3d00000 0 0x40000>, <0 0x3d9e000 0 0x1000>, <0 0x3d61000 0 0x800>;
    reg-names = "kgsl_3d0_reg_memory", "cx_mem", "cx_dbgc";
    interrupts = <0 300 4 0>;
    iommus = <&gpu_smmu 0 0x401>;
    status = "disabled";
};
```

| 项 | 值 | 行 |
|---|---|---|
| 主寄存器 | `0x3d00000` size `0x40000` | :73 |
| cx_mem | `0x3d9e000` size `0x1000` | :73 |
| cx_dbgc | `0x3d61000` size `0x800` | :73 |
| 中断 | GIC SPI **300**，level-high (`4`) | :75 |
| IOMMU | `&gpu_smmu`, streamid **0**, SMR **0x401** | :76 |
| compatible | `qcom,adreno-650.2` | :72 |

**注意 `0x401`**：这是 `iommus` 的第二个 cell。低 8 位 `0x01` 是 SMR 的 ID，
`0x400` 是 `SMR_VALID`(bit31 之上)… 实际含义按 Linux `arm,smmu` 绑定：
`iommus = <&smmu streamid smr>`，smr = `0x401` → masked 后启用。这条比我们从厂商
DT 反推的更明确：**GPU 走 SID0**。

### 5.2 `gmu@3d6a000`（`dts/sm8250.dtsi:80-89`）

```dts
gmu: gmu@3d6a000 {
    compatible = "qcom,adreno-gmu-650.2", "qcom,adreno-gmu";
    reg = <0 0x3d6a000 0 0x30000>, <0 0x3de0000 0 0x10000>,
          <0 0xb290000 0 0x10000>, <0 0xb490000 0 0x10000>;
    reg-names = "gmu", "rscc", "gmu_pdc", "gmu_pdc_seq";
    interrupts = <0 304 4 0>, <0 305 4 0>;
    interrupt-names = "hfi", "gmu";
    iommus = <&gpu_smmu 5 0x400>;
    status = "disabled";
};
```

| 窗口 | 基址 | size | reg-name | 行 |
|---|---|---|---|---|
| GMU | `0x3d6a000` | `0x30000` | `gmu` | :82 |
| RSCC | `0x3de0000` | `0x10000` | `rscc` | :82 |
| PDC | `0xb290000` | `0x10000` | `gmu_pdc` | :83 |
| PDC_SEQ | `0xb490000` | `0x10000` | `gmu_pdc_seq` | :83 |

中断：**SPI 304 = `hfi`，SPI 305 = `gmu`**（:85-86）。
IOMMU：`&gpu_smmu` streamid **5**, SMR `0x400`（:87）—— GMU 自己的 SMMU 上下文。

**这四个窗口完全对齐 `A650Gmu.h:8` 的注释**：GMU 块 `0x3d6a000`、RSCC `0x3de0000`、
PDC `0xb290000`。注意 kit 只用了 **3 个**窗口（core/rscc/pdc），`gmu_pdc_seq`
(`0xb490000`) 虽在 DT 里，但 **kit 未映射、未使用**（`A650Gmu.h:17` 的
`A650GmuWindows` = 3）。

### 5.3 `gpu_smmu`（`dts/sm8250.dtsi:91-97`）

```dts
gpu_smmu: iommu@3da0000 {
    compatible = "qcom,sm8250-smmu-500", "qcom,adreno-smmu", "arm,mmu-500";
    reg = <0 0x3da0000 0 0x10000>;
    #iommu-cells = <2>;
    #global-interrupts = <2>;
    status = "disabled";
};
```

- 基址 `0x3da0000` size `0x10000`（:93）
- `#global-interrupts = <2>`（:95）—— 全局中断 2 个，其余 per-context-bank
- **注意：此节点没有 `interrupts`、没有 `clock-names`/`clocks`、没有 `power-domains`。**
  这是一份**精简的骨架**（status=disabled，由板级 DTS 补全）。所以**不能**从这份 DT
  抄到 GPU SMMU 的时钟/电源域清单 —— 那部分**未包含**。

### 5.4 别的节点（与 GPU 无关，但说明这是个"能跑起来的 SoC 描述"）

- CPU 拓扑 `:15-31`：A55×4（`cpu@0/100/200/300`）+ A77×4（`cpu@400..700`），
  `timebase-frequency = <19200000>`（:18）
- GICv3 `:43-51`：dist `0x17a00000` + redist `0x17a60000`，`redistributor-stride = <0 0x20000>`
- UFS `:55-67`、USB `:124-154`、QUPv3 `:158-165`

---

## 6. 寄存器全表：`kits/Sm8250Platform/A650GmuPower.h`（**最高价值之一**）

文件头 `A650GmuPower.h:2-18` 声明：这是 pipa `GpuProbe.cpp` modes 2/3/5/6 的纯 C 子集，
"A650 CX power-on, GPU clock bring-up, and AOP command-DB parser"，来源
"Linux v6.6 `clk-rcg2.c` / `gpucc-sm8250.c` / `gcc-sm8250.c` / `gdsc.c` / `cmd-db.c`"。

### 7 个 MMIO 窗口（`A650GmuPower.h:26-39`）

```c
enum {A650GpuWinGccGpu, A650GpuWinGccVote, A650GpuWinGpucc, A650GpuWinSmmu,
      A650GpuWinGpu, A650GpuWinGmu, A650GpuWinRscc, A650GpuWindows};
```

| # | 窗口 | 基址 | size/备注 | 行 |
|---|---|---|---|---|
| 0 | GCC_GPU | `0x171000` | GCC `0x100000`+`0x71000` | :26 |
| 1 | GCC_VOTE | `0x152000` | GCC `0x100000`+`0x52000` | :27 |
| 2 | GPUCC | `0x3d90000` | size `0x9000` | :28 |
| 3 | SMMU GR0 | `0x3da0000` | size `0x10000` | :29 |
| 4 | GPU | `0x3d00000` | size `0x40000` | :30 |
| 5 | GMU | `0x3d6a000` | size `0x30000` | :31 |
| 6 | RSCC | `0x3de0000` | size `0x10000` | :32 |

AOP command-db：`A650_CMD_DB_BASE 0x80860000`, `A650_CMD_DB_BYTES 0x20000`（:35-36）。

### GPUCC 寄存器（`A650GmuPower.h:62-73`，来源 `gpucc-sm8250.c`）

| 宏 | 偏移 | 含义 | 行 |
|---|---|---|---|
| `A650_CC_CX_GDSCR` | `0x106c` | `gpu_cx_gdsc`：SW_COLLAPSE bit0 | :62 |
| `A650_CC_GX_GDSCR` | `0x100c` | `gpu_gx_gdsc`：**"owned by GMU"** | :63 |
| `A650_CC_CX_GDS_HW_CTRL` | `0x1540` | VOTABLE `gds_hw_ctrl` | :64 |
| `A650_CC_AHB_CLK` | `0x1078` | `gpu_cc_ahb_clk` | :65 |
| `A650_CC_CX_GMU_CLK` | `0x1098` | `gpu_cc_cx_gmu_clk`：wake/sleep 字段 | :66 |
| `A650_CC_CXO_CLK` | `0x109c` | `gpu_cc_cxo_clk` | :67 |
| `A650_CC_SMMU_VOTE_CLK` | `0x5000` | `gpu_cc_hlos1_vote_gpu_smmu_clk` | :71 |
| `A650_CC_GMU_RCGR` | `0x1120` | `gpu_cc_gmu_clk_src` cmd_rcgr | :72 |
| `A650_CC_PLL1_MODE` | `0x100` | `gpu_cc_pll1`（此处只读） | :73 |

> **注意 `:63` 的注释 `gpu_gx_gdsc: owned by GMU`** —— 明确说 GX GDSC 由 GMU 接管，
> 不是 HLOS 直接 collapse 的。这与我们"两个 GDSCR 都 on"的状态需要对照：
> 若 GX GDSCR 该由 GMU 管，HLOS 强行打开 GX GDSC 可能与 GMU 状态机冲突。

`gpu_cc_cxo_aon_clk` 是 `0x1004`，但 `:68-70` 明确注明 **"The GMU clock sequence does
not write it, so it is not defined here"** —— 这是很好的示范：未使用就明确标注
"不是遗漏"，我们可以照抄这个注释风格。

### SMMU 全局空间 0（`A650GmuPower.h:92-99`）

```c
#define A650_SMMU_SCR0      0x000
#define A650_SMMU_ID0       0x020
#define A650_SMMU_ID1       0x024
#define A650_SMMU_ID2       0x028
#define A650_SMMU_GFSR      0x048
#define A650_SMMU_SMR(n)    (0x800 + 4 * (n))
#define A650_SMMU_S2CR(n)   (0xc00 + 4 * (n))
#define A650_SMMU_MAX_SMR   128u
```

**关键：这里只有 global space 0，完全没有 context bank 寄存器（没有 SCTLR/TSBR/
CBAR/Mair/CBNDX），也完全没有 `tsb` 这个词。** 见第 8 节。

### 其他

- `A650_RBBM_STATUS_BYTES (0x0210 * 4u)` = **`0x840`**（相对 GPU `0x3d00000`，
  绝对 `0x3d00840`）—— `A650GmuPower.h:102`
- GDSC flags：`PWR_ON = bit31`、`SW_COLLAPSE = bit0`、`POLL_US = 2000`（:76-78）
- `A650_GDSC_PWR_ON` / `A650GmuGdscIsOn()`（:206）

---

## 7. `soc.toml` 与 `source_repository` 用法

`soc.toml` 全文只有 7 行（`soc.toml:1-7`）：

```toml
"schema_version" = 2
["soc"]
"name" = "sm8250"
"description" = "Qualcomm SM8250 / SM8250-AC (kona)"
"source_repository" = "https://github.com/torvalds/linux"
"source_revision" = "5b0764a53235d3c77e1ed674e836e1b3fe1a4b1f"
```

**它是怎么"用"这个源的？** —— **不下载、不构建、不取文件。** 证据：

- `soc.toml` 里**没有**任何 `files` / `sources` / `extract` / `path` 字段，只有
  `source_repository` + `source_revision` 两个**出处标注**字段（:5-6）。
- `README.md:13-16` 把它描述成**文档性引用**："Hardware descriptions use
  `arch/arm64/boot/dts/qcom/sm8250.dtsi` at revision `5b0764a...`"
- 真正被"取用"的产物已经**固化**在仓库里：`dts/sm8250.dtsi` 的内联注释
  `dts/sm8250.dtsi:4-7` 说明寄存器范围"come from"该文件；`A650GmuPower.h:6-7`
  说明寄存器偏移"matching ... Linux v6.6 `gpucc-sm8250.c`/`gcc-sm8250.c`"。
- `A650Gmu.h:7` 同理：寄存器 dword 偏移来自 `a6xx_gmu.xml.h` / `a6xx.xml.h`。

**结论**：`source_repository` 是**溯源元数据**（供人核对"这个数字哪来的"），
不是构建期的取源机制。kit 由**手工移植**生成（`README.md:19-20`：
"taken from the SM8250 + A650 port at UniXNU-pipa ... and host-tested here"），
不是脚本从 torvalds/linux 自动生成。

---

## 8. 核心判断：能否解决「读 `tsb` 死机」

### 7.1 直接答案：**不能。这个项目完全没有 SMMU 上下文 / `tsb` 相关内容。**

否证证据（全部为全仓库 grep，`scannedFiles=18`，无排除外的遗漏）：

| 检索项 | 结果 |
|---|---|
| `tsb` / `TSB` | **0 命中** |
| `RBBM_SECVID` | **0 命中** |
| `mmu.secured` / `secured` / `SECVID` / `SECURE` | **0 命中** |
| `context bank` / `CBAR` / `SCTLR` / `TSBR` / `TTBR` / `CBNDX` / `MAIR` | **0 命中** |
| `iommu` | 仅 4 处，全在 DTS（`sm8250.dtsi:76,87,91,94`） |

**唯一的 SMMU 代码只碰 global space 0**（`A650GmuPower.c:258-286`）：
读 `SCR0`(0x000)、`ID0`(0x020)、`ID1`(0x024)、`ID2`(0x028)、`GFSR`(0x048)，
再按 `ID0 & 0xff` 的 SMR 数量遍历 `SMR(i)`(0x800+4i) 找第一个 valid，
读一次 `S2CR(i)`(0xc00+4i)。**没有一次 context bank 访问，没有 TSB。**

而 `A650Gmu.h:9-10` 把这件事**显式划出边界**：

> "No clock, power, **SMMU** or GX action happens here: the caller has CX on, the GMU clocks
> running and **the GMU's own SMMU context mapping the four memory regions**."

即：**SMMU 上下文（`tsb` 所在之处）是"调用方"的责任，作者明确没做。**
我们要的答案它没有。

### 7.2 但它给了三条**可直接转化为实验**的线索

#### 线索 A（最有价值）：`GX-gated space` 的判据不是 GDSCR 的 `PWR_ON`

`A650GmuPower.c:288-297`：

```c
/* RBBM_STATUS is in the GX-gated space, so it needs both domains on. */
else if (r->cc != A650GpuDone || !A650GpuGdscIsOn(r->cx_gdscr) ||
         !A650GpuGdscIsOn(r->gx_gdscr)) {
    r->gpu = A650GpuSkippedPrereq;      /* ← 前置条件不满足就根本不读 */
} else {
    A650GpuRead(io, r, A650GpuWinGpu, A650_RBBM_STATUS_BYTES, &r->rbbm_status);
```

这是与我们 `tsb` 死机**同构**的问题（读一个 gated 空间的寄存器 → 挂），
而它的处理是：**用显式前置条件挡住，不读**。

**关键差异点**：这里的 `GX-gated` 是**硬件域**概念，而 kit 在别处判断 GX 是否真上电，
用的是 **GMU 报告的状态寄存器**，不是 GDSCR 的 `PWR_ON` bit31：

- `A650Gmu.c:323` `GMU_SPTPRAC_PWR_CLK_STATUS = 0x50d0` → 绝对地址 **`0x3d6a000 + 0x14340 = 0x3d7e340`**
- `A650Gmu.c:324` `GX_OFF_BITS 0xc0` = `GX_HM_GDSC_POWER_OFF`(bit6) | `GX_HM_CLK_OFF`(bit7)
- `A650Gmu.c:376` `r->gx_on = status == Success && !(r->gx_after & GX_OFF_BITS)`

> **可直接做的实验**：我们现在"两个 GDSCR 都 on"是**从 GPUCC 的 GDSCR 读 bit31** 得到的。
> 但 kit 判 GX 上电用的是 `SPTPRAC_PWR_CLK_STATUS` 的 **bit6/bit7**。
> **两者不必然一致** —— GDSCR bit31=1 只说明"没被 collapse"，不代表 GX 的 HM
> (head-mount) 电源/时钟真的在跑。若 `SPTPRAC` 的 bit6 或 bit7 仍置位，
> 那就说明 **GX 实际并未上电**，此时读任何 GX-gated / secured 空间（`tsb` 若属此类）
> 都会挂。**建议先把这个寄存器读出来对照。**

#### 线索 B：GX 归 GMU 所有，HLOS 直接开可能与 GMU 打架

- `A650GmuPower.h:63`：`#define A650_CC_GX_GDSCR 0x100c /* gpu_gx_gdsc: owned by GMU */`
- `A650GmuPower.c:193-196`：
  > "Mode 3: gdsc_enable for `gpu_cx_gdsc`. It is VOTABLE with `gds_hw_ctrl`, so the sequence is
  > `gdsc_toggle_logic`'s: clear SW_COLLAPSE, wait 1 us, then poll `gds_hw_ctrl` for PWR_ON up to
  > STATUS_POLL_TIMEOUT_US. **GX is never touched: the GMU owns it.**"

这份代码**只让 HLOS 开 CX，从不开 GX**；GX 由 GMU 通过 HFI 的
`GX_BW_PERF_VOTE`(msg 30) + `OOB_GPU_SET`(HOST2GMU bit30 / GMU2HOST bit31) 打开
（`A650Gmu.c:354-379`）。

> **可检验的假设**：若我们当前是 HLOS 手动把 GX GDSCR 打开（因为我们"两个 GDSCR 都 on"），
> 这与 kit/Linux 的做法**相反**。尤其 `A650Gmu.h:76` 写明 GX 上电走的是
> "`hw_init` 的 `a6xx_gmu_set_oob(GMU_OOB_GPU_SET)`"。**先 OOB 还是先手动 GDSC**，
> 顺序反了可能让 GMU 与 HLOS 的电源状态机不同步，从而 gated 空间访问挂死。

#### 线索 C：`RBBM_STATUS` 的**确切偏移**（我们目前唯一的 RBBM 邻域锚点）

`A650GmuPower.h:101-102`：

```c
/* Window 4 (GPU): RBBM_STATUS. */
#define A650_RBBM_STATUS_BYTES        (0x0210 * 4u)   /* dword offset -> byte */
```

→ dword `0x0210` = **byte `0x840`**，相对 GPU 基址 `0x3d00000` → 绝对 **`0x3d00840`**。

**但请注意**：kit 只给了 `RBBM_STATUS` **一个** RBBM 寄存器。我们关心的
`RBBM_SECVID_*` 系列**完全没有**。所以：
**"`tsb` 属 `RBBM_SECVID_*` 且未配 `mmu.secured` 时不可读"这个假设，本项目无法证实也无法证伪。**
它的价值仅在于提供了 `RBBM_STATUS` 的位置，可作为"读 RBBM 窗口是否安全"的**探针**：
先用 `0x3d00840` 试读，若 `RBBM_STATUS` 都读不了，说明 GX 空间整体不可达，
`tsb` 更不可能读。

### 7.3 GMU 上电序列 vs 我们：6 处可能不同

| # | kit 的做法 | 文件:行 | 我们的疑点 |
|---|---|---|---|
| 1 | **Phase 1 纯只读前置检查**，三个条件（`SYSRESET==1`、`RSCC_SEQ_BUSY==0`、`HFI_CTRL_STATUS&1==0`）任一不满足**立即返回，不写一个字节** | `A650Gmu.c:140-149` | 我们是否在不确定状态下就开始写？ |
| 2 | RSC 序列器微码是 **a650 专属 5 个字** `0xeaaae5a0 / 0xe1a1ebab / 0xa2e0a581 / 0xecac82e2 / 0x0020edad` | `A650Gmu.c:168-170` | 若我们抄了 A740 的微码 → 必错 |
| 3 | PDC **只做 `SEQ_START=0` + `ENABLE_PDC=0x80000001`**，TCS 命令归 AOP，**不写** | `A650Gmu.c:171-172` | 我们是否多写了 PDC TCS？ |
| 4 | 固件**逐字回读校验**；12 个 boot 寄存器**写后也全部回读**比对 | `A650Gmu.c:215-223, 238-241` | 我们是否只写不验？ |
| 5 | release 顺序 `SYSRESET=1` → `PWR_COL_CP_RESP=0` → `SYSRESET=0`；ready 值**按固件版本分支**（`<=0x20010004` → `0xbabeface` 全掩码，否则 `0x100`/`0x1ff`） | `A650Gmu.c:249-255` | 我们用哪个 ready 值？版本对不上会一直超时 |
| 6 | `GMU_RPMH_CTRL \|= 0x00000f11`，只置位不覆写（读-改-写） | `A650Gmu.c:236` | 直接写常量会清掉已有 vote |

另一条**症状级**对照（`A650Gmu.c:334-338`，commit `52bab45` 修的就是这个）：
> "a re-vote sent the HFI message — which the GMU accepted, `fix149` read `hfi=0` — and then
> waited 100 polls on an OOB ack nothing was going to raise (`oob=101`), returning
> `A650GmuTimeout`. That is why the level never left 7."

**"HFI 消息被 GMU 接受了（hfi=0）但后续 OOB/ack 永远不来"** —— 这个症状形态
（HFI 通、fence ALLOW、但下一步等不到响应而挂）与我们描述的现场有相似性。
它的结论是：**HFI vote 与 OOB 上电握手是两件独立的事，不能捆在一起等同一个 ack。**

### 7.4 明确说出来：它**没做**什么

为避免误判，以下功能**确认未包含**（不是"没找到"，是查过没有）：

- ❌ **SMMU context bank 编程**（无 SCTLR/TSBR/TTBR/CBAR/CBNDX/MAIR）
- ❌ **`mmu.secured` / `RBBM_SECVID_*` / 任何 secured 配置**
- ❌ **A650 的 3D 后端**：无 ring buffer、无 Command Processor（CP）、无 `a650_sqe.fw` 微码、
  无 `CP_*` 寄存器、无 `VPC/SP/TP/RB` 等 3D 块寄存器。只有 **`a650_gmu.bin`**（GMU 固件）
- ❌ **display 相关**（无 MDP/DSI/DP 代码）
- ❌ **`Adreno650` 组件或 backend**（`configs/sm8250.config:2-3` 明说
  "The A650 GPU path is not provided by any catalog component yet"，
  且 `CONFIG_XNU_NATIVE_ADRENO` **is not set**）
- ❌ 外部依赖头 `AdrenoFirmware.h` / `AdrenoHfiVotes.h` / `AdrenoHfiStartup.h`
  **不在本仓库**（来自 UniXNU 的 `AdrenoFirmware` 组件，`README.md:44-45`）

### 7.5 对"读 `tsb` 死机"的最终结论

> **本项目不能解决 `tsb` 死机。** 它对 SMMU 只做到"读 global space 0 认 ID"，
> context bank（`tsb` 所在）明确被作者划给调用方，且全仓库没有 `secured` 概念。
>
> **它能提供的是"同构问题的正确处理范式"和三个可执行实验**：
> 1. 读 `SPTPRAC_PWR_CLK_STATUS`(`0x3d7e340`) 的 bit6/bit7 —— 判别 GX 是否**真的**上电，
>    而不是只看 GDSCR 的 `PWR_ON`；
> 2. 用 `RBBM_STATUS`(`0x3d00840`) 做窗口可达性探针，确认 GX 空间是否整体可读；
> 3. 复核 GX 的上电路径 —— kit 说 GX 归 GMU（"GX is never touched: the GMU owns it"），
>    若我们在手动开 GX GDSCR，顺序与 Linux 相反，值得怀疑。

---

## 9. 对我们的实际价值排序

| 价值 | 内容 | 理由 |
|---|---|---|
| **高** | `A650GmuPower.h` 的 **7 窗口 + GCC/GPUCC 寄存器表**（每个带 Linux 源文件名） | 我们"从厂商 kernel 反推"的正是这些；这里有带出处的一手表，可直接交叉验证。特别是 `CX_GDSCR 0x106c`、`GX_GDSCR 0x100c`、`CX_GMU_CLK 0x1098`、`GMU_RCGR 0x1120`、`SMMU_VOTE_CLK 0x5000` |
| **高** | `A650Gmu.c` 的**冷启动 7 phase 顺序 + 关键常量**（`FENCE_RANGE`、`RPMH_CTRL_VOTES 0xf11`、`DTCM_BASE 0x10004000`、`ICACHE_IOVA 0x4000`、`DUMMY_IOVA 0x60000000`） | 这是一份经过主机测试的 a650 专属序列，不是 A740 的 |
| **高** | `A650GmuPower.c` 的 **AOP command-db 完整格式**（magic、slave 记录、24 字节条目、`aux` 偏移） | 我们的 BCM 地址只能从这里取；且 `CN0` 本机 `0x50074` ≠ Linux `0x500a4` 证明了必要性 |
| **中** | `dts/sm8250.dtsi` 的 GPU/GMU/SMMU 节点（基址/大小/中断/HFI 304/GMU 305/iommus streamid） | 可与我们厂商 DT 反推结果逐项对照 |
| **中** | 两条 SMP 补丁 | kona 的 MPIDR Affinity1 编号 + E/P cluster —— 我们要跑满 8 核时的现成参考 |
| **低** | `soc.toml` / `AGENTS.md` / `README.md` | 只是组织方式的范例（`source_repository` 仅作溯源，不取源） |
| **零** | `patches/xnu/` 对 GPU 的贡献 | 纯 SMP |
| **零** | 对 `tsb` 问题的直接帮助 | 见第 8 节 |

### 关于"能不能直接用它的代码"的现实约束

1. **依赖不在本仓库**：`A650Gmu.c:3-4` 需要 `AdrenoFirmware.h`（`AdrenoFirmwarePlanGmu`/`AdrenoFirmwareRegion`）、
   `AdrenoHfiVotes.h`（`AdrenoHfiArcVotes`）；`A650Gmu.h:13` 需要 `AdrenoHfiStartup.h`。
   这些来自 UniXNU 的 **`AdrenoFirmware` 组件**（`README.md:44-45`）。
2. **需要板级驱动填充 `A650GmuIo` + `A650GpuIo` 两套回调**（两者签名刻意一致，
   `A650GmuPower.h:166-176` 说明"one board driver therefore implements one set of callbacks
   and fills both structs"）。
3. **未接线**：`configs/sm8250.config:2-3` 说 GPU 路径"not provided by any catalog component yet"。



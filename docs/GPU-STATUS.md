# GPU 状态（基线 `gpu-baseline-20261120`）

> **基线 commit**：`cd29553`　**tag**：`gpu-baseline-20261120`（annotated，`git show gpu-baseline-20261120`）
> **设备**：Xiaomi Pad 5 Pro 12.4（dagu），SM8250-AC，Adreno 650 `Adreno650v3`，8 GB
> **系统**：iPadOS 17.7.11 (21H461)，UniXNU / XNU，启动链 PBL→XBL→ABL→BootShim→Mu-Silicium UEFI→UniXNU menu→DarwinBoot→XNU
> 本文描述**该 commit 上的事实**。后续每推进一步，在本文件追加一节，**不要改写历史结论**。

---

## 0. 一句话

GMU 冷启动 → 八条 HFI → GX 上电，这一段在真机上**稳定复现**；
GX 上电之后（OOB 门、GPU CSR、CP），**整条路已经完整跑通过一次**，但**偶发整机静默重启**。
截至本基线，11 次有日志的真机运行里**只有 1 次异常**（`boot-keepalive-20261120`）。

---

## 1. 重要更正：之前"GPU CSR 访问不稳定，5 次镜像挂在 5 个地方"的说法不成立

判据很简单：探针正常返回时会打印 `dagu-gmu: done (level 2)`。逐份 msgbuf 核对：

| 说法 | 事实 |
|---|---|
| "5 次镜像挂在 5 个不同地方" | **10 次运行正常返回**（日志里有 `done (level 2)`），只有 1 次没返回 |
| 那些"挂点" | 是当时**代码还没写那么远**（每轮只往前推一段），日志自然停在那里，不是挂 |
| GPU CSR 读取 | 到达该处的 5 次运行（`rbbm2` / `streams` / `gpuwin` / `cpb` / `p34a`）**全部成功** |

**结论：不要因为旧结论去重做已经成立的部分。** `tsb=0` / `rbbm_status=0x1` 是可靠读数，不是侥幸。

---

## 2. 已验证、可稳定复现

以下为真机 msgbuf 原文（`boot-cpb-20261120`，`[ 秒]` 前缀已去掉）。

### 2.1 CM3 冷启动

```
dagu-gmu: cold start success phase=8 blocks=16 reset_verified=0 fw_version=0x20010008
          fw_init_result=0x00000100 hfi_status=0x00000001 ready(fw=1 hfi=1)
```

### 2.2 八条 HFI 全部 ack

```
dagu-hfi:   id=1  (fw_ver)             -> success ack_words=1 ack[0]=0x20010008
dagu-hfi:   id=4  (performance)        -> success
dagu-hfi:   id=3  (bandwidth)          -> success
dagu-hfi:   id=11 (feature_ecp)        -> success
dagu-hfi:   id=11 (feature_clocks_on)  -> success
dagu-hfi:   id=11 (feature_bus_on)     -> success
dagu-hfi:   id=11 (feature_rail_on)    -> success
dagu-hfi:   id=14 (core_start)         -> success
dagu-hfi:   id=10 (start)              -> success
dagu-hfi:   id=30 (gx_bw_perf_vote)    -> success
```

### 2.3 GX 上电

```
dagu-hfi: gx_gdscr=0xf8222800 (pwr_on=1) sptprac_pwr_clk=0x00000000
          gmu2host=0x08000001 ao=0x00000000
```

`pwr_on=1` + `sptprac_pwr_clk=0x00000000` ⇒ GX 段电源与时钟都在。八档 DCVS 先把 `freq=7`
推上去是这一步成立的前提。

### 2.4 GPU CSR 可读

```
dagu-cp: clocks before ahb=0x00000001 off=0 en=1 cxgmu=0x00004ff1 off=0 en=1
dagu-cp: gx_on=1 pwr=0x00000000 gpu_window=1
dagu-cp: gbif_halt <- 0 (0x3c45)
dagu-cp: tsb 00000000 00000000 00000000 00000000
dagu-cp: rbbm_status=0x00000001 gpu_idle=0x00000000
```

`rbbm_status=0x1` = RBBM 空闲，GPU 核心活着；`tsb` 全 0 = 没有未决的翻译旁路事务。

### 2.5 CP 寄存器写入与回读

```
dagu-cp: rb_base=0x60030000 rb_cntl=0x0000020c
         sqe_base=0x60050000 apriv=0x0000006e
```

### 2.6 SQE 微码映射与校验

```
dagu-cp: sqe 31632 bytes at pa=0xd3a4b000 iova=0x60050000 mismatches=0
         ring pa=0xd3a43000 scratch pa=0xd28f4000
```

### 2.7 GPU 独立上下文（bank 2）

```
dagu-cp: gpu context bank 2 ready ttbr0=0x00010000d3a53000
```

### 2.8 CP 起来了吗？还没有

```
dagu-cp: stream[0] s2cr=0x00000002 want=0x80000002 bank=2 REJECTED
dagu-cp: CP start skipped; the stream did not take
dagu-cp: cp_me_init rptr=0 rbbm=0x00800005 after timeout
```

`REJECTED` 是当时还没搞清 EXIDS 编码（`SMR` bit31 在 EXIDS 模式是 RES0，有效位是
`S2CR` bit10），已经由 `241763a` 修好，但**修好的镜像 `boot-exids-20261120.img` 从未上过真机**。
所以「CP 是否真能跑起来」目前**未知**，不是失败。

---

## 3. 真机运行台账

`sha` 为镜像 sha256 前 32 位。镜像保留在 `dagu-measured/images/`。

| 镜像 | sha256(32) | 这一轮要验的东西 | 结果 |
|---|---|---|---|
| `boot-dcvs8c-20261119` | `08c077a929db87ef46d02c0beac7c9bf` | 八档 DCVS + `freq=7` → GX 上电 | ✅ `pwr_on=1` |
| `boot-rbbm2-20261119` | — | 第一次读 `rbbm_status` | ✅ `0x1` |
| `boot-streams-20261119` | — | SMMU 流表快照 | ✅ |
| `boot-gbif-20261120` | — | 清 `GBIF_HALT` | ⚠️ `gpu_window=0`，窗口映射被拒，整段跳过 |
| `boot-clocks-20261120` | — | GPUCC `ahb`/`cx_gmu` 时钟回读 | ✅ `ahb=1 en=1`，`cxgmu=0x4ff1` |
| `boot-gpuwin-20261120` | — | `GBIF_HALT=0` 之后读 CSR | ✅ `tsb`/`rbbm` 均正常 |
| `boot-safe-20261120` | — | 不再在 GX 上电时清 GBIF，只读状态 | ✅ 完整返回 |
| `boot-p34a-20261120` | — | SQE 映射 + CSR + OOB 三次全超时 | ✅ 完整返回 |
| **`boot-cpb-20261120`** | `6a03f62fee1a965e91c35bf519f59ae4` | **CP 全流程**：CP 寄存器、上下文、流、`CP_ME_INIT` | ✅ **唯一一次整条路走完**（流被判 REJECTED） |
| `boot-readonly-20261120` | — | — | ❌ 零 `dagu-` 行：boot-args 掉了，无信息 |
| `boot-rebuilt-20261120` | — | — | ❌ 同上 |
| **`boot-keepalive-20261120`** | `61733b9a30b2a5e60dbbad7f1367f95d` | keepalive 写 + CSR | ❌ **整机静默重启**（见 §4） |
| `boot-exids-20261120` | `c3db95ee502116d67c8a762227e44a26` | EXIDS 流编码修复 | ⬜ 已构建，**未上真机** |
| `boot-probe2-20261120` | `725115a6d7cc2e1a54651b8e59b70592` | 完整 HFI 参数 | ⬜ 已构建，**未上真机** |

---

## 4. 唯一一次失败：`boot-keepalive-20261120`

日志停止位置（原文）：

```
dagu-hfi: boot_slumber=0x00000000 gx_vote_idx=0x00000002 mx_vote_idx=0x00000002
dagu-hfi: oob attempt 0 req=BIT(22) ack=BIT(30) intr_en_0 0x00000001 -> 0x00400001
dagu-hfi: oob attempt 0 TIMEOUT (gmu2host=0x08000001)
dagu-hfi: oob attempt 1 req=BIT(16) ack=BIT(24) intr_en_0 0x00400001 -> 0x00410001
                                    ← 之后没有任何输出，整机重启
```

对比同样代码、同样序列、**没有出事**的 `boot-safe` / `boot-cpb`：

```
dagu-hfi: oob attempt 1 req=BIT(16) ack=BIT(24) intr_en_0 0x00400001 -> 0x00410001
dagu-hfi: oob attempt 1 TIMEOUT (gmu2host=0x08000001)
dagu-hfi: oob attempt 2 req=BIT(30) ack=BIT(31) intr_en_0 0x00410001 -> 0x40410001
dagu-hfi: oob attempt 2 TIMEOUT (gmu2host=0x08000001)
```

**结论：挂点在 `GmuOobGpuSet()` 里 attempt 1 之后那个 `GMU2HOST_INTR_RAW_INFO` 轮询读，
不是 GPU CSR。** 触发不是代码差异（那段代码三份镜像完全一致），而是时序/固件状态。

**最可疑的原因：AHB fence 关着就在读 GMU 寄存器。**
现在的顺序是（`DaguGpuSmmuProbe.cpp`）：

1. `2827-2831` 写 `OOB_BOOT_OPTION` / `GX_VOTE_IDX` / `MX_VOTE_IDX`
2. `2850-2876` **三次 OOB 门尝试**，每次都轮询读 `GMU2HOST_INTR_RAW_INFO`（`0x5196*4`）
3. `2880` **才**写 `A6XX_GMU_AO_AHB_FENCE_CTRL = 0`（`0x24C40`）把 fence 打开

vendor 的快照路径是「先把 fence 置 ALLOW，再读寄存器」。也就是说，第 2 步的读全部发生在
fence 可能仍关闭的时候 —— fence 关着访问 GMU 寄存器，AHB 事务一直不返回，就是静默重启。

---

## 5. 用真机换来的硬件/固件行为差异（照抄 vendor 源码会踩）

| # | 事实 | 源码依据 | 后果 |
|---|---|---|---|
| 1 | `A6XX_GBIF_HALT`（word `0x3c45`）是 **CX arbiter halt**，vendor 只在 **GX 关闭时**清 | `adreno.c:2130`、`adreno_a6xx_gmu.c:377` | GX 上电后清它 = 让 GPU 向未编程的 SMMU 发交易，静默重启 |
| 2 | 这个 SMMU 是 **EXIDS 模式**（`ID0.EXIDS=1`）：`SMR` bit31 是 RES0，流有效位是 **`S2CR` bit10（EXIDVALID）**，SID/MASK 是 16 位 | 实测回读：写 `0x80000000` 形式读回丢位 | 按 legacy 写法配流永远 `REJECTED` |
| 3 | `gpu_cc_ahb_clk` / `gpu_cc_cx_gmu_clk` 的 CBCR 里 **bit31 = halt**、**bit0 = enable**，固件启动后可能重新门控 | 实测 `ahb=0x1`、`cxgmu=0x4ff1` | 门控关掉后碰 GPU 就挂总线 |
| 4 | GX keepalive 是 `A6XX_GMU_GMU_PWR_COL_KEEPALIVE`（`0x1F8C3` word ⇒ 本窗口 `0x1430C`） | `a6xx_reg.h:1047`、`adreno_a6xx.c:1010` | 不写它，`pwr_on=1` 只是快照，随时可能被固件收回 |
| 5 | OOB 门有三套编码：`22/30`（`GMU_OOB_BOOT_SLUMBER`，真正给 GX 上电的那个）、`16/24`（`oob_gpu`）、`30/31`（部分 vendor 分支） | `a6xx_gmu.h:136-138`、`a6xx_gmu.c:538` | 只试一套会误判"门坏了" |
| 6 | AHB fence：`A6XX_GMU_AO_AHB_FENCE_CTRL`（`0x23B10` word ⇒ `0x24C40`）、`STATUS`（`0x23B13` ⇒ `0x24C4C`） | `adreno_a6xx_gmu.c` snapshot 路径 | fence 关着读 GMU/GX 寄存器会挂（见 §4） |
| 7 | 固件从不抬 host 中断（`gmu2host` 只有固件自己置的位），HFI 应答只能靠轮询队列 | 实测 | 别等中断，`HfiWaitOnce` 就是轮询 |
| 8 | 把 `HOST2GMU_INTR_EN_0..3` 全置 1 会把 `FW_INIT_RESULT` 顶成 `0x900` | 实测 | 只置需要的那一位 |
| 9 | GMU 窗口寄存器偏移 = `word * 4 - 0x6A000`（GMU base `0x3D00000`） | 多个偏移交叉验证一致 | 换算错了就是访问别人的寄存器 |

---

## 6. 代码地图（本 commit）

```
UniXNU-dagu/
├── package/
│   ├── DaguGpuSmmuProbe.cpp        3621 行  主探针（GMU 冷启动 + HFI + GX + CSR + CP）
│   │   ├── 181-208   DescriptorAddress              页表遍历
│   │   ├── 234-341   MapWindow/Read32/Write32/InitIo  窗口映射与 MMIO 访问
│   │   ├── 408-419   BootArg                        所有开关都从这里来（默认 0）
│   │   ├── 590-731   Inventory/ScanWindow            SMMU 只读盘点
│   │   ├── 842-1091  BuildAndInstall                建上下文（页表 + CB 寄存器）
│   │   ├── 1092-1195 GMU IO 抽象（GmuRead32/GmuWrite32/GmuWaitUs）
│   │   ├── 1215-1303 DecodeGmuStream                GMU 的流表自描述
│   │   ├── 1304-1319 RouteS2cr / RouteSmr           EXIDS 编码（bit10 / 16 位 SID）
│   │   ├── 1650-1730 GmuInstallContext              GPU 专用上下文 bank
│   │   ├── 1731-2407 GmuColdStart                   CM3 上电、复位、搬固件
│   │   ├── 2716-2764 ComputePerformance             八档 DCVS 表 + 带宽表
│   │   ├── 2803-2820 GmuSptpracEnable               SPTPRAC 上电
│   │   ├── 2821-2891 GmuOobGpuSet                   OOB 门三连试 + fence 打开 ← §4 挂点
│   │   ├── 2893-3208 GmuHfiStartup                  八条 HFI + GX + CSR + CP
│   │   │     3032    GX 状态打印（pwr_on）
│   │   │     3044    GPUCC 时钟回读/恢复
│   │   │     3075    keepalive 写 0x1430C ← 位置需要提前，见 §8
│   │   │     3080    GPU CSR 读（tsb）、3084 rbbm_status
│   │   │     3099+   CP 寄存器；3142 上下文 bank；3161 流；3172 CP_ME_INIT
│   │   ├── 3408-3544 dagu_gpu_smmu_probe_run        SMMU/GPUCC 侧入口（dagu-gpu-smmu）
│   │   └── 3545-3621 dagu_gmu_probe_run             GMU 侧入口（dagu-gmu）
│   ├── hfi/AdrenoFirmware.{c,h}    69+41 行   CM3 固件装载与复位
│   ├── hfi/AdrenoHfi.{c,h}        134+60 行   HFI 队列传输（kgsl 表布局，flush dcache 顺序）
│   ├── hfi/AdrenoHfiStartup.{c,h} 157+75 行   八条启动命令的报文
│   └── hfi/AdrenoHfiVotes.{c,h}    89+42 行   DCVS / 带宽投票表
├── scripts/build-dagu-gmu-probe.py 232 行
│       把 a650_gmu.bin (41548 B, sha256 df79fa84…) 与 a650_sqe.fw (31632 B,
│       sha256 b4c27420…) 嵌成 DaguGmuFirmware.c / DaguSqeFirmware.c
└── board.toml  第 154 行 kernel_args 里固定了三个开关键
```

**板上诊断是怎么进来的**：唯一被强制装载的 board archive 是 `libShengUfs.a`，
探针挂在 `NativeUfs.cpp` 里 `boot_log_tick(0)` 之后的弱引用调用上（`patches/shengufs-dagu.patch`）。

---

## 7. 开关表（boot-args，默认全部 0 / 静默返回）

| 开关 | 默认 | 作用 |
|---|---|---|
| `dagu-gpu-power=<1..6>` | 0 | GPUCC/CX 上电与时钟（6 = 全开，其它探针的前置条件） |
| `dagu-gmu=<1..2>` | 0 | GMU 侧探针：1 = 盘点，2 = 含冷启动 |
| `dagu-gmu-hfi=1` | 0 | 八条 HFI + GX + CSR + CP 全段 |
| `dagu-gmu-hfiraw=1` | 0 | 用 kgsl 布局重写队列表后重发（调试用） |
| `dagu-gmu-sptprac=1` | 0 | 在 GX 之前先给 SPTPRAC 上电（**现在默认关**，会让时序更难懂） |
| `dagu-gmu-priv=1` | **1** | 上下文特权位（唯一默认开的） |
| `dagu-gmu-bank=`, `-actlr`, `-tcr`, `-wb`, `-poison`, `-lenient`, `-trace` | 0/1 | 上下文构造与页表实验中用 |
| `dagu-gpu-smmu=<1..3>` | 0 | SMMU 侧只读盘点（1 GPUCC+kgsl-smmu，2 加 apps_smmu/GMU/RSCC，3 加 GPU 窗口） |
| `dagu-aopdb=1` | 0 | 解析 AOP 命令库 |
| `dagu-gmu-tables=1` | 0 | 打印 GMU 资源表 |

**当前在 `board.toml` 里固定的三个**：`dagu-gpu-power=6` `dagu-gmu=2` `dagu-gmu-hfi=1`。
每个开关默认 0 且静默返回，所以掉一个参数的表现是「机器正常启动、一个 `dagu-` 行都没有」——
这已经发生过三次（`boot-readonly` / `boot-rebuilt` 就是），排查时**先确认 boot-args 在不在**。

---

## 8. 下一步（按顺序，一步一镜像）

### 第 1 步：把 fence 和 keepalive 提到 OOB 之前（最可能一步解决 §4）

- `GmuOobGpuSet()` 开头补 `Write32(kWinGmuWin, 0x24C40, 0)`（fence → ALLOW），再读 `0x24C4C` 打印状态；
- 删掉 `2880` 那份（已提前，不再需要两次）；
- `GmuHfiStartup()` 里在 `start`（id=10）ack 之后、`GmuOobGpuSet()` 之前写 `0x1430C = 1`（keepalive），
  现在它写在 `3075`，太晚了；
- **判定成功**：日志里出现完整的 `oob attempt 0/1/2` 三条 TIMEOUT（或一次 ack），然后
  `gx_gdscr=… pwr_on=1`；连续 3 次运行都不重启。

### 第 2 步：给 OOB/CSR/CP 全段加独立开关 `dagu-gpu-csr`（默认 0）

目的：让**默认镜像稳定地停在 GX 上电**，坏的那一段永远要显式打开。
改法本身很小：`GmuHfiStartup()` 在 `3032` 的 GX 状态打印之后立刻
`if (BootArg("dagu-gpu-csr", 0, 2) == 0u) { kprintf(...); return; }`（函数是 `void`，不用重排缩进）。
实验时把 `dagu-gpu-csr=1` 写进 `unixnu.local.toml`（已被 `.gitignore` 忽略）。

### 第 3 步：全程埋点，钉死"哪一条访问会挂"

每个 GMU/GPU 寄存器读写前先 `kprintf`（`kprintf` 走串口/UFS 日志，先落盘再访问），
第 1 步如果还偶发重启，第一次能跑完的运行就能给出确定答案。

### 第 4 步：回到 CP 主线（这才算驱动跑起来）

1. 先验证 EXIDS 流编码：`boot-exids-20261120.img` 从未上过真机，**先跑它**
   （期望 `stream[0] s2cr=0x…2 want=… bank=2 ok`）；
2. `CP_SQE_CNTL(0x808)=1` 之后 `CP_RB_WPTR(0x807)=9`，轮询 `CP_RB_RPTR(0x806) >= 9`；
3. 期望 `dagu-cp: cp_me_init rptr=9 … after done`，`rbbm_status` 不应再出现 `0x00800005`（CP 未初始化位）。

CP 常量（已核对，勿改）：

```
CP_RB_BASE/HI      0x800/0x801 = ring  VA 0x60030000
CP_RB_CNTL         0x802       = 0x20C
CP_RB_RPTR_ADDR    0x804/0x805 = scratch VA 0x60040000
CP_RB_WPTR         0x807       = 9
CP_RB_RPTR         0x806       （轮询）
CP_SQE_CNTL        0x808       = 1（清 SQE_HALT）
CP_SQE_INSTR_BASE  0x830/0x831 = sqe VA 0x60050000
CP_APRIV_CNTL      0x844       = 0x6E
```

### 第 5 步之后（还没开始，按依赖排）

`_set_secvid` / `a6xx_start` 对齐 → GPU 流的 SID 确认（现在假定 4；`smr[0]=0x84000005` 说明 ID=5 是 GMU）→
per-level ARC votes（`dagu-aopdb` 已能解析出 id/addr）→ 真实带宽表（现在用 `ComputePerformance` 的过渡表）→
真正的 kgsl 驱动骨架（`IOService` 子系统、命令提交、电源管理）。

---

## 9. 怎么复现 / 怎么验证

```bash
# Mac 侧（唯一权威代码 + 编译主机），每个新 shell 先：
export PATH="$HOME/llvm-env/bin:$HOME/.local/bin:$HOME/bin:$PATH"
export CLANG_BIN=$HOME/env-llvm15/bin
export UNIXNU_PROBE_CAVE_BASE=0xFFFFFFF0073F92D8
cd /Users/mymac/Desktop/work/unixnu-dagu-3/UniXNU
```

完整构建链（bootstrap、挂 DMG、owner 密钥、`XNU_VERIFIED_ROOT_ARCHIVE`、payload、
`inject-menu-ui.py --scale 4`）见 **[BUILD-GUIDE-FULL.md](BUILD-GUIDE-FULL.md)**，不要凭记忆敲。

```bash
# 只改探针或内核（payload 不变）：
../UniXNU-dagu/scripts/build-all.sh kernel
../UniXNU-dagu/scripts/build-all.sh package
../UniXNU-dagu/scripts/build-all.sh firmware

# payload 要变（包括 board.toml 里的 kernel_args）：一条命令把 payload + [ui] + bootimg 全做完
../UniXNU-dagu/scripts/build-boot.sh
```

> ⚠️ **不要用 `build-all.sh all`**：它的 payload 步骤没有 `--owner-trust-cache`
> 和 `--data-ramdisk`，也不做 `[ui]` 注入，出来的镜像 AMFI 会拒（"unsuitable CT
> policy 0"）且菜单少一张卡。payload/bootimg 一律走 `build-boot.sh`。待修，见 §11。

刷机（**只 `fastboot boot`，不写分区**）：

```powershell
fastboot boot boot-<name>.img
# 取日志
adb pull /path/to/msgbuf.txt
```

日志落点：Windows `bootlog/<镜像名>/untagged-<id>/msgbuf.txt`。

**双系统注意**：本机是 Android + UniXNU 双系统，分区叫 `unixnu`。
要写 userdata 镜像时是 `fastboot flash unixnu userdata-root.sparse.img`，**不是** `flash userdata`。
kernel 与 root 共用同一套 owner 密钥，所以 `boot.img` 与 `userdata-root.sparse.img` **必须同批**，
混用旧镜像会因为签名不匹配起不来。

---

## 10. 仓库卫生（踩过的坑，别再踩）

- `drivers/ShengUfs` 在 `git status` 里**永远是 ` m`**：构建时会通过符号链接把
  `patches/shengufs-dagu.patch` **原地打进子模块**。这是设计，不是脏改动，**不要 revert、不要 commit**。
- `.cache/firmware/target-volumes/` 里是 5.1 GB 的 Apple DMG 和两个挂载点，已在 `.gitignore` 里排除
  （`8a1be66`）。唯一的例外是 `044-76034-038.dmg` —— 它是 85 字节的占位符号链接，仍被跟踪。
- **`rm -rf out/dagu` 会连带删掉 `tree/build/verified-root-host/keys/`（owner 密钥对，只生成一次、从不入库）**，
  一旦删掉，`verified-root.dylib`、两份 `verification.json`、archive-18 全部要重建（已经因此重来过一次）。
- 所有提交**只在本地**，没有 `git push`（按 AGENTS.md §2.7/§3.2 需先获明确许可）。

---

## 11. 已知的建置脚本缺陷（待修，未改动）

1. **`scripts/build-all.sh` 的 `payload` / `bootimg` 步骤是旧的**，与 `build-boot.sh`
   不一致：
   - 缺 `--owner-trust-cache`（负载没有外部 trust cache，AMFI 拒签名）；
   - 缺 `--data-ramdisk`（Data seed）；
   - 不调 `inject-menu-ui.py`（菜单 scale 回到 5，第四张卡不画）。
   **已修**（2026-11-20）：`build_payload` / `build_bootimg` 现在都直接调 `scripts/build-boot.sh`，
   `all`/`full` 用 `build_boot_once` 一次做完 payload + [ui] + bootimg；且两条路线末尾都会跑
   `scripts/verify-boot-artifacts.py`，缺 `[ui]` 或缺 `kernel.macho.trustcache` 直接让构建失败。
2. `unixnu build` 不带子命令会选 `all` 并被 argparse 拒掉，所以任何文档/脚本都必须
   显式写步骤名。
3. `unixnu` 子命令建议始终带 `--out ../UniXNU-dagu/out`，否则会写到
   `UniXNU/out`（官方仓库），也就是说会在零修改的地方产生产物。
   现在 `UniXNU/unixnu.local.toml`（已 gitignore）里固定了 `out`、`uefi`、
   `dtb`、`data_ramdisk`、`unique_chip_id`、`target` 和探针开关，命令可以省参数。
## GPU 进度（2026-11-21 04:40 收工快照）

### 一、阶段状态

| 阶段 | 内容 | 状态 | 依据 |
|---|---|---|---|
P0 | 只读探针 | ✅ | — |
P1a | GMU 冷启动（7 phase） | ✅ | 与参考 kit `A650GmuPower.c` **零差异**（同一份代码） |
P1b | HFI 握手（10 条命令） | ✅ | 全 success，`firmware_error=0` |
P2 | GX 上电 | ✅ | `gx_gdscr=0xf8222800 pwr_on=1`，终点与参考 `A650Gmu.c:376` 一致 |
P2b | AOP cmd-db 解析 | ✅ **本次完成** | `0x80860000` 解析成功，16 档 × 3 域 |
P2c | GPU 地址空间 / SMMU | ✅ **本次完成** | 3 段映射、页表建好、`fault=0 gfsr=0`、context bank 2 ready |
P3 | **CP 启动（微码 / ring kick）** | ❌ **当前卡点** | 挂在 context bank ready 之后 |
P4 | 命令提交 / PM4 | ⬜ | — |
P5 | Metal 前端 | ⬜ | 官方只支持 A740 |

### 二、本次突破（2026-11-21 凌晨）

**① AOP command database 解析成功**

原厂 `inputs/stock.fdt` 里有确切位置：`/reserved-memory/reserved-memory@80860000`，
`compatible="qcom,cmd-db"`，`reg=0x80860000/0x20000`。周围是 `no-map` 空洞
（`hyp@0x80000000`、`uefi log@0x80880000`、`smem@0x80900000`），所以扫描范围取
`0x80600000/0x280000`（覆盖 `xbl_aop_region` + cmd-db 节点，全在声明过的 carve-out 内）。

```
candidate at 0x80860000 magic=ok parse=Success
gfx=16 levels  mx=16  cx=16  gmxc=0（可选，缺失符合参考预期）
SH0=0x00050004  MC0=0x00050000  ACV=0x0005007c  CN0=0x00050074
```

解析器**原样移植**自 `kits/Sm8250Platform/A650GmuPower.c:59-121`（含 `A650DbIdIs`/`A650DbInBounds`
与常量 `MAGIC=0x0c0330db`、`DATA_OFFSET=144`），只改符号前缀避免与 `A650GmuPower.c` 撞符号。

**② HFI 消息改用真实投票**

| | 之前 | 现在 |
|---|---|---|
`performance` | 8 档共用一个 flat vote | **逐档真实 corner** |
`bandwidth` | 1 档、0 条命令 | **3 条 DDR + 1 条 CNOC** |

投票编码：`corner<<16 | secondary_idx<<8 | primary_idx`（`AdrenoHfiVotes.c:17-38`）
- `performance`：gfx(主)+mx(副) → GPU 八档；cx(主)+mx(副) → GMU 两档（`A650Gmu.c:392-398`）
- `bandwidth`：159 words 布局见 `AdrenoHfiStartup.c:71-76`，按 `A650Gmu.c:399-412` 填

**参考未包含、我们没动**：频率表（参考自己也硬编码自 DTS opp）、DDR 第二档带宽。

**③ GPU 地址空间建好**

```
rb_base=0x60030000  rb_cntl=0x0000002c  sqe_base=0x60050000
build success ranges=3  root=0xd3af9000  table_pages=3  leaf_pages=17  start_level=1
  range[0] lova=0x60030000 -> pa=0xd3ae9000 bytes=0x8000
  range[1] lova=0x60040000 -> pa=0xd29f7000 bytes=0x1000
  range[2] lova=0x60050000 -> pa=0xd3af1000 bytes=0x1000
program success phase=5 writes=13 enabled=1 tlb_sync=1 fault=0x00000000 sctlr=0x00000167
gfsr=0x00000000 after program
leaf walk lova=0x60030000 levels=3 pa=0xd3ae9000 -> mapped
gpu context bank 2 ready  ttbr0=0x00010000d3af9000
→ 然后死机
```

`fault=0` 且 `gfsr=0` ⇒ **SMMU 映射本身是对的**。

### 三、死机点演进（这条线最重要的指标）

| 时间 | 死在哪 |
|---|---|
之前（PARKED 时） | 读第一个 GPU CSR 就锁死总线 |
2026-11-21 前几轮 | 读 `tsb` 挂（前置条件逐个验证：fence / GBIF / CX） |
**2026-11-21 本轮** | **`gpu context bank 2 ready` 之后** |

**累计排除五个假设**：OOB 门不可用（前三次 TIMEOUT）、fence ALLOW 缺失、GBIF 未清、
CX 未上电（实测 `cx_on=1`）、`tsb` 读本身（现在 `rbbm_status` 能读）。

### 四、两个新观察（未定论）

1. **OOB 这次 acked**：`oob acked after 1 polls`（以前三次全 TIMEOUT）。
   本轮只改了两条 HFI 消息（`id=3 bandwidth`、`id=4 performance`），
   最可能是**完整的带宽表让 GMU 武装了 ack**。
   **判定实验**：只回退 bandwidth，看 OOB 是否退回 TIMEOUT。
   ⚠️ 日志里 `acked` 那行没带 door 位号，需要补 `req=BIT(%u) ack=BIT(%u)` 才能定论是哪个门通的。
2. **`sm8250-common` 的判断**：kit 只到 GX 上电，**没有 CP**。所以 P3 必须从厂商 Linux kernel
   `drivers/gpu/msm` 的 `a6xx_cp_init` / `a6xx_start` 那一套推。

### 五、下一步（P3：CP 启动）

1. 从厂商 kernel 读 CP 启动序列（`adreno_a6xx_gpu.c` 的 cp_init / start）
2. **先只读观测**：`CP_SQE_CNTL` / `CP_STATUS` / `CP_ME_CNTL` + ring 的 `rptr`/`wptr`
3. **拿到这些之前不要做 ring kick** —— 这是它自己的注释也写明的
4. 每步一条判据，一次一个变量

### 六、参考与文档

| 资源 | 用途 |
|---|---|
`plans/GPU/GPU-KERNEL-NOTES.md` | 寄存器地图、上电时序、读 CSR 条件、§11 排除清单、§12 引用链更正、§13 死机点 |
`plans/GPU/SM8250-COMMON-ANALYSIS.md` | 与参考 kit 的逐项对照（845 行） |
`mirror/refs/UniXNU-sm8250-common/kits/Sm8250Platform/` | A650 GMU 参考实现（与我们的 7 phase 零差异） |
`mirror/Xiaomi_Kernel_OpenSource/drivers/gpu/msm/` | CP 启动的唯一依据 |
`inputs/stock.fdt` | cmd-db 等保留区位置的权威来源 |

### 七、默认镜像状态

`kernel_args` **19 条**，所有 GPU 探针由 boot-arg 门控
（`dagu-cmddb=1` + `dagu-gpu-power=6` + `dagu-gmu=2` + `dagu-gmu-hfi=1`），
**默认启动完全不碰 GPU**，机器可用。
## GPU 当前状态（2026-11-21 07:10 快照，commit `7236500`）

> 这一节描述**当前磁盘上的真实状态**。中间的反复改动（删了又恢复）不写在这里，
> 只写结论；git 历史里能查到每一步。

### 一、当前状态：移植完成的 base 版本，GPU 不运行

```
package/A650/                          移植的 A650 驱动（来自 UniXNU-sm8250-common）
├── A650Gmu.c / .h                     GMU 冷启动（RSC/PDC、固件、boot 寄存器、HFI）
├── A650GmuPower.c / .h                CX 上电、GPU 时钟、AOP cmd-db 解析
├── A650GmuRegions.c / .h              a650_gmu.bin 区域表
├── DaguA650GmuEntry.c                 入口：dagu-a650=<level>
├── DaguA650Platform.cpp               平台胶水：窗口映射、内存、延时、回调实现
├── firmware/                          7 个固件 + FIRMWARE.md（用户授权入库）
└── tests/                             参考项目的主机测试 + run-host-tests.sh

board.toml archives:  build-dagu-a650-gmu.py   ← kit 真的在编译、链接进内核
kernel_args:          dagu-a650=2              ← 只打印，不碰任何寄存器
```

**真机构建与运行验证**（`4f3b7f0b…` / kernel `f2cf3477…`）：

```
进程 95   panic 0   SpringBoard 崩 0   accepted=4   运行 173 秒
dagu-a650: kit linked chip_id=0x06050002 windows=3 core=0x30000 rscc=0x10000 pdc=0x10000
dagu-a650: cold_start=0x… load_and_start_hfi=0x… build_startup=0x…
```

**四个档位的实际行为**：

| 档位 | 行为 | 安全性 |
|---|---|---|
`dagu-a650=0`（默认） | 立即返回 | 安全 |
`dagu-a650=1` | 打印 kit 形状 | 安全 |
**`dagu-a650=2`** | **打印形状 + 三个入口地址** | **安全（当前状态，真机验证过）** |
`dagu-a650=3` | 调 `A650GmuBringup(3)` → `A650GmuClocksEnable(6)` → `A650GmuLoadAndStartHfi` | ❌ **整机死机** |

### 二、已经验证的事实

| 项 | 结论 | 依据 |
|---|---|---|
移植来源 | `UniXNU-sm8250-common` @ `a67a9bf` | 比 `feeds.toml` 钉的 `166235ec` 新，含 `52bab45`（`A650GmuSetFreq`，HFI vote 与 OOB 解耦） |
移植忠实度 | ✅ 主机测试 PASS | `A650GmuRegionsTests`，含**真实固件**：`planner success, 16 blocks, 41292 payload bytes of 41548` |
芯片识别 | ✅ `chip_id=0x06050002` | SM8250-AC，与 `alioth` 同颗 |
窗口映射 | ✅ `core=0x3d6a000/0x30000` 三窗口 | 与 kit 要求一致 |
固件加载 | ✅ `fw=41548` | sha `df79fa84…` |
首次硬件读 | ⚠️ `win=0 off=0x14000 value=0` | 这是 `GMU_CM3_SYSRESET`，kit 要求读到 1 |

### 三、失败点与根因判断

**只做 `LoadAndStartHfi` 时**（不带上电/时钟）：

```
LoadAndStartHfi -> Busy
  phase=1  write_attempts=0  read_attempts=1  poll_reads=0
  r32 win=0 off=0x14000 value=0x00000000 ret=0
```

kit 源码判据（`A650Gmu.c:143-144`）：读 `GMU_CM3_SYSRESET`，**值必须为 1**（GMU 处于复位保持），否则返回 `Busy`。

⇒ **我们的 GMU 不在复位保持状态。** 最可能的原因：**没有先上电和供时钟**——参考 README 明确要求先跑 `A650GpuBringup`（modes 1–3：GCC、`gpu_cx_gdsc` 上电、两个 SMMU 时钟）和 `A650GmuClocksEnable`（mode 6：GPLL0 votes、`gpu_cc_gmu_clk_src` 200 MHz、五个 GMU 分支）。

**补上这两步后**：**整机死机，且没有任何日志**（`bootlog/` 下连目录都没有）。

⇒ 挂点在 `A650GpuBringup` 或 `A650GmuClocksEnable` 里面，而那两步**要写 GCC / GDSC / 时钟寄存器**——写操作比读操作危险得多（读挂是总线 stall，写挂是直接锁死）。

### 四、下一步（下次接手从这里开始）

**不要再一次性跑完整的 bringup。** 拆成单步，一次只做一个操作：

```
dagu-a650=10   →  只做 A650GpuBringup 的只读部分（mode 1，README 说 never writes）
dagu-a650=11   →  只做 gcc_gpu_cfg_ahb_clk 使能
dagu-a650=12   →  只做 gpu_cx_gdsc 上电
dagu-a650=13   →  只做两个 SMMU 时钟
dagu-a650=14   →  只做 A650GmuClocksEnable
dagu-a650=3    →  全部串起来（当前会死机的那个）
```

**第一步用 mode 1（从不写）**，先验证窗口映射和 GCC 读是否正常——那一步绝对安全，能确定问题在"读"还是"写"。

### 五、参考资料与恢复路径

| 资源 | 位置 |
|---|---|
参考实现 | `mirror/refs/UniXNU-sm8250-common/kits/Sm8250Platform/` |
寄存器地图 / 上电时序 | `plans/GPU/GPU-KERNEL-NOTES.md`（§6 上电时序、§7 读 CSR 条件、§11 排除清单） |
参考项目逐项对照 | `plans/GPU/SM8250-COMMON-ANALYSIS.md`（845 行） |
旧手搓探针（含 SMMU 映射实现） | git tag `gpu-probe-v1-20261121` |
移植/固件/测试的中间提交 | `abf3fa3`（固件入库）、`022f627`（kit 首次编入）、`cc13087`（入口修正） |

### 六、已知缺口（记录在案，不是猜测）

1. **`iova == pa`**：四块 GMU 内存区（icache/dummy/log/hfi）没有真实的 SMMU 上下文映射，GMU 通过自己的 SMMU 访问时可能失败。
2. **GPU 主体窗口 `0x3d00000` 故意不映射**：mode 3/6 都不读它；历史上读这个块三次都挂总线。
3. **`A650GmuClocksEnable` 依赖的 OPP/频率表**：cmd-db 里没有，参考实现也是硬编码自 DTS opp，我们用的是 kit 的默认表。

---

## GPU 进度（2026-11-24 收工快照）— 当前阻塞点已换

> 本节描述 2026-11-24 的事实，与上面各节（11-20/11-21 的旧探针路径）**不是同一条代码路径**：
> 那几节是 kit 的 level 2 形状探针，本节是 `package/A650` 自建 kit 的 level 3 冷启动。

### 一、一句话

**GMU 的 CM3 能跑我们的代码，但它发出的第一笔外部内存访问永远不完成、也不报错。**

### 二、怎么证明的（最小自写固件 oracle）

把 41 KB 厂商固件换成自写的 96–176 字节微固件（`dagu-a650-stub=2`），用 DTCM breadcrumb 记录进度：

| 观察 | 结论 |
|---|---|
| `bc=0x000000a5` | CM3 确实执行了我们的代码（内部写正常）|
| `bc=0x000000a1` | 卡在第一条**外部** store 上，第二条都发不出去 |
| 没有 `0x0000badd` | HardFault 处理器从未执行 → **不是总线错误，是永远不返回** |
| `icache[0]`/`dummy[0]` 恒为 0 | 写没有落到我们映射的内存 |
| SMMU 无对应 fault（`far` 里没有 `0x4000`/`0x60000000`）| 那笔事务**没到 SMMU 的匹配逻辑** |

### 三、已排除（28 个变量，逐个上机验证）

HFI 队列表格式 · 释放后我们自己的读 · 释放写本身 · SID 5 / SID 4 / DT 全部 SID · 128 条 SID 全路由（会撞安全流导致重启）·
AHB fence 两种写法 · CX 电源域 · GMU 时钟 · RSC/PDC ucode · TBU halt · GMU 写缓冲 · 页表 `Privileged`/`Execute` ·
TCU 全局 TLB 失效 · S2CR 的 BYPASS 类型（硬件锁死）

### 四、下一步

判 v54 的 `bc`（`0xbadd` = 事务到了 SMMU 被 FAULT 拒；`0xa1` = 从未到达），据此二选一：
查 SMMU 翻译配置，或查 GMU 上游（wrapper / NoC / TZ 侧初始化）。

**完整证据链**：`docs/gpu-re/05-FINDINGS-20261124.md`（28 条，含镜像名与结果）；
逆向三份对照在 `docs/gpu-re/01..04`。

---

## GPU 进度（2026-11-25 冻结）

**GPU 工作在此暂停，转做显示与用户态。** 一句话结论：

> GPU 硬件是好的（Android 下 Adreno650v3 满速运行）；卡在 **GPU SMMU 的数据通路**——它在 XNU 运行之前就已经不工作，
> 剩下的一步在安全侧（TZ/PIL），AP 侧无法完成。

完整的证据链、已排除项、代码现状与如何继续，见 **`docs/gpu-re/00-STATUS.md`**（入口）
与 `docs/gpu-re/05-FINDINGS-20261124.md`（308 行，v23→v71 逐条实验）。

代码侧：临时 UEFI 探针已移除（`17c2af7` / `0e90a69`），`package/A650` 的诊断开关保留并已文档化，
`board.toml` 默认 `dagu-a650=3 dagu-a650-stub=2`（真固件在 SMMU 不可用时会冻机，微固件可正常开机）。

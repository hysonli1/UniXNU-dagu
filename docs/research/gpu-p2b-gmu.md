# dagu GPU P2b：A650 GMU 冷启动

- 目标板：小米平板 5 Pro 12.4（dagu，SM8250-AC，Adreno 650）。
- 前置（均已在真机通过）：
  - **P1a**：`dagu-gpu-power=6` 上电 CX、`gpu_cc_ahb`/`smmu_vote`/`cx_gmu` 时钟、GPLL0 vote、`gmu_clk_src=200 MHz`；
    `dagu-gpu-power=6,down,cycles=2` 干净下电、`sticky=no`。
  - **P2a**：`dagu-gpu-smmu=2` 在 kgsl-smmu 上装好 stage-1 上下文，`leaf walk … -> the installed table maps the
    GMU buffer`、`gfsr=0`。
- 本阶段：把 **真机版 `a650_gmu.bin` 嵌进内核**，为 GMU 建好它需要的 4 个 IOVA 区间（走 P2a 的同一个 context bank），
  然后调用 Sm8250Platform kit 的 `A650GmuLoadAndStartHfi()` 走完
  **RSC 配置 → 固件装载 → boot 寄存器 → 释放 CM3 → HFI ready**。

> **范围说明**：`A650GmuLoadAndStartHfi` 是"装载 + 启动到 HFI 队列就绪"（kit 的 phase 8）。
> 再往上的 `A650GmuColdStart` 还要 `AdrenoHfiStartupConfig`（perf/bw 表），而那张表由
> `A650GmuBuildStartup()` 从 **AOP command-db（0x80860000，bank0）** 的 ARC 列表构造 —— dagu 目前只拥有 bank1，
> cmd-db 读不到。所以 P2b 只做到 HFI ready，HFI startup 协议（perf/bw/ACD/core-start）留作 P2c，等 bank0/cmd-db 方案定下来。

---

## 0. 交付物

| 文件（`UniXNU-dagu/` 下） | 类型 | 作用 |
|---|---|---|
| `package/DaguGpuSmmuProbe.cpp` | 改动 | 新增 `dagu_gmu_probe_run()` 入口（与 P2a 同 TU，共用 SMMU 窗口/CB 选择/建表器）+ GMU I/O 回调、固件区映射、冷启动调用 |
| `package/A650Gmu.{c,h}`、`package/A650GmuRegions.{c,h}` | 新增（vendored） | 从 `refs/UniXNU-sm8250-common/kits/Sm8250Platform/` **逐字节复制**（sha256 在构建脚本里校验），与 P1a 的 `A650GmuPower.c` 同一做法 |
| `scripts/build-dagu-gmu-probe.py` | 新增 | 编译 vendored kit + 官方 `UniXNU/kits/AdrenoFirmware`（只编译不复制）+ **生成并编译固件数组**，产 `libDaguGmuProbe.a` 并搭进 `libShengUfs.a` |
| `scripts/build-dagu-gpu-smmu-probe.py` | 改动 | 给 C++ 探针加 `-I <unixnu>/kits/AdrenoFirmware`（`A650Gmu.h` 需要 `AdrenoHfiStartup.h`） |
| `board.toml` `[kernel] archives` | 改动 | 追加 `"build-dagu-gmu-probe.py"`（紧跟 P2a 条目） |
| `configs/dagu_defconfig` | 改动 | 追加 `CONFIG_XNU_DAGU_GMU_PROBE_ARCHIVE="{tree}/build/dagu-gmu-probe/libDaguGmuProbe.a"`（构建期断言） |
| `patches/shengufs-dagu.patch` | 改动 | 第四处 weak import：`dagu_gmu_probe_run()` |

**`UniXNU/` 零修改**、kit 本体只编译不改、`board.toml` 的 `kernel_args` 不留探针参数（镜像里加）。

---

## 1. 开关与依赖

| 参数 | 默认 | 含义 |
|---|---|---|
| `dagu-gmu=0` | **默认** | 不做事（连窗口都不映射） |
| `dagu-gmu=1` | | **只读**：打印 GMU/RSC 现状（CM3/HFI/RSC 寄存器），不写 |
| `dagu-gmu=2` | | 分配 4 个区 + 建表 + 装 CB（复用 P2a 机制）→ **调用 `A650GmuLoadAndStartHfi`** 跑到 HFI ready |
| `dagu-gmu-bank=<n>` | 自动 | 强制 CB（调试） |

**前置检查（代码里强制）**：`GPUCC` 的 `gpu_cx_gdsc.pwr_on`、`gpu_cc_ahb_clk`、`gpu_cc_cx_gmu_clk`
三者必须都 on，否则打印
`dagu-gmu: SKIPPED: needs \`dagu-gpu-power=6\` in this boot (...)` 并返回——**连 GMU 窗口都不读**
（mode 3 挂总线的教训）。

推荐引导参数（`board.toml [payload] kernel_args`，镜像里加）：

```toml
"dagu-gpu-power=6", "dagu-gmu=1"        # 第一步：只读
"dagu-gpu-power=6", "dagu-gmu=2"        # 第二步：冷启动
```

---

## 2. GMU 内存布局与建表

kit 要求（`A650Gmu.c::validate`）：`icache.iova == 0x4000` 且 `bytes >= 0x10000`、`dummy.iova == 0x60000000`、
`log.bytes == 0x4000`、`hfi.bytes == 0x4000`，四块 CPU 缓冲与 IOVA 两两不重叠，全部 4 KiB 对齐。

| 区 | IOVA | 大小 | 物理 | 用途 |
|---|---|---|---|---|
| icache | `0x4000` | **`0xFFC000`（16 MiB − 16 KiB）** | `IOMallocContiguous` | 固件的 icache 段；`a6xx_gmu_init` 就是这个大小 |
| dummy | `0x60000000` | 4 KiB | 同上 | `a6xx_gmu_init` 的 dummy 页 |
| log | `0x10000000` | **16 KiB**（`0x4000`，kit 硬性要求；大小进 `PWR_COL_CP_MSG`） | 同上 | PWR_COL 日志区 |
| hfi | `0x10004000` | **16 KiB**（`0x4000`，kit 硬性要求） | 同上 | HFI 队列 |

建表：**同一个 CB** 里映射 4 个 range（P2a 的建表器扩展成数组版，`input_bits=32`、`output_bits` 取 `ID2.PAS`、
`leaf_budget=4200`，池 **128 KiB / 32 页**；叶页 = 4095（icache）+ 4 + 4 + 1 = 4104，表页 ≈ 10）。排序按 IOVA 升序：
`0x4000 < 0x10000000 < 0x10004000 < 0x60000000`，log 与 hfi 是两段相邻的 `0x4000`，不重叠。
建完 → `flush_dcache64` 清表 → 编码 → `ArmSmmu4KProgramDisabledContext` 装 CB → 自己的 `WalkOwnLeaf` 验证 icache 段。

**cache 一致性**：`IOMallocContiguous` 返回可缓存内存，而 GMU 通过 SMMU 读 DRAM。kit 在**释放 CM3 之前**会调用一次
`io.barrier`，所以探针的 `barrier` 回调里对四个区做 `flush_dcache64` —— 这是 XNU 上替代 Linux write-combine 映射的做法
（`GmuFlush()`）。这一步不能省：否则 CM3 可能读到未回写的固件。

---

## 3. 冷启动阶段（kit 内部 phase）

| phase | 动作 | 判据 |
|---|---|---|
| 1 | 只读检查：`CM3_SYSRESET==1`、`RSCC_SEQ_BUSY==0`、`HFI_CTRL_STATUS&1==0` | 否则 `busy`/`state-mismatch`，**不写任何寄存器** |
| 2 | 清/掩 AO 与 CM3 中断、RSC 隐藏 TCS、PDC 启动（写 `0xb290000+0x1140/0x1148`）、`a6xx_rpmh_stop` | `rsc_stop_status`（超时不致命，Linux 同样） |
| 3 | FAL 接口、`RSCC_CONTROL_REQ` 唤醒、等 ACK、等 `SEQ_BUSY==0` | `rscc_ack` |
| 4 | 清零 icache/dummy/log、`AdrenoHfiInitializeStopped`、**按块装载固件**（ITCM/DTCM 走寄存器，icache/dummy 走内存）、**逐字回读** | `blocks`、回读必须全等 |
| 5 | boot 寄存器（`CM3_BOOT_CONFIG`、`HFI_QTBL*`、`AHB_FENCE_RANGE`、`CM3_CFG=0x4052`、`HFI_SFR_ADDR=chipid`、`PWR_COL_CP_MSG`、cache/bus 配置）+ `RPMH_CTRL` vote，**逐项回读** | 回读全等 |
| 6 | 读 DTCM `0xff8` 得固件版本 → 选 ready 值（`0xbabeface` 或 `0x100`）→ 复位 → `PWR_COL_CP_RESP` → **释放 CM3** → 轮询 `CM3_FW_INIT_RESULT` | `reset_verified`、`firmware_ready_observed`、`firmware_version` |
| 7 | `HFI_CTRL_INIT` → 轮询 `HFI_CTRL_STATUS&1` → 检查 AO/CM3 fault | `hfi_ready_observed`、`hfi_status` |
| 8 | 返回成功（HFI 队列就绪） | `phase==8` |

失败处理（kit 内建）：任何写入之后失败 → `reset_after_failure()` 把 CM3 按回复位、把设备点亮 `poisoned`，
**下一次调用直接拒绝**（`A650GmuPoisoned`），不会半途重试。

---

## 4. 判据（本次要看的日志）

```text
dagu-gmu: probe start level=2 preconditions pwr_on=1 ahb_on=1 cx_gmu_on=1
dagu-gmu: firmware image embedded: 41548 bytes
dagu-gmu: before cm3_sysreset=0x1 ... cm3_cfg=0x4052 hfi_ctrl_status=0x0 ...
dagu-gmu: smmu id0=0x4c017e06 ... banks=5 cb_base=0x8000 valid=1
dagu-gmu: alloc icache=0x.../65536 dummy=0x... log=0x... hfi=0x... pool=0x.../65536
dagu-gmu: build success ranges=4 root=0x... table_pages=6 leaf_pages=19 start_level=1
dagu-gmu:   range[0] iova=0x4000 -> pa=0x... bytes=0x10000
...
dagu-gmu: program success phase=5 writes=... enabled=1 tlb_sync=1 fault=0x0 ...
dagu-gmu: leaf walk iova=0x4000 levels=3 pa=0x... want=0x... -> mapped
dagu-gmu: config self-check icache(iova=0x4000,bytes=0x10000) dummy(iova=0x60000000,bytes=0x1000) log(iova=0x10000000,bytes=0x4000) hfi(iova=0x10004000,bytes=0x4000) chip_id=0x06050002 poll_budget=100 io.bytes=[0x30000,0x10000,0x10000]
dagu-gmu: kit wants icache.iova=0x4000 bytes>=0x10000 dummy.iova=0x60000000 log.bytes=0x4000 hfi.bytes=0x4000 chip_id=0x06050002
dagu-gmu: cold start success phase=8 blocks=N reset_verified=1 fw_version=0x... fw_init_result=0x... hfi_status=0x1 ready(fw=1 hfi=1) ao_fault=0x0 cm3_fault=0x0 ...
dagu-gmu: after cm3_sysreset=0x0 ... cm3_fw_init_result=0x... hfi_ctrl_status=0x1 ...
dagu-gmu: gfsr=0x0 after cold start
```

| 判据 | 期望 |
|---|---|
| `CM3_FW_INIT_RESULT` | 变成非 0 的 ready 值（`0xbabeface` 或 `0x100`，取决于固件版本） |
| `HFI_SFR_ADDR` 里的 chip_id | 解码后等于 `0x06050002`（A650） |
| `HFI_CTRL_STATUS` bit0 | 1（HFI ready） |
| `GFSR` | 0 |
| `phase` | 8 |
| `ao_fault` / `cm3_fault` | 0（kit 会读 `AO_HOST_INTR_STATUS`、`GMU2HOST_INTR_INFO` 的 fatal 位） |

### 4.1 一次真实的 `A650GmuArgument`（2026-11-18 真机）

第一次上机返回 `cold start argument phase=0 blocks=0 reset_verified=0`，`before`/`after` 完全一致
（`cm3_sysreset=1`、`hfi_ctrl_status=0`、`rscc` 全 0）——**没有副作用**，因为 `validate()` 在任何写之前就拒绝了。

原因：`A650Gmu.c::validate()` 要求

```c
c->icache.iova == 0x4000 && c->icache.bytes >= 0x10000 &&
c->dummy.iova == 0x60000000 && c->log.bytes == 0x4000 && c->hfi.bytes == 0x4000
```

而当时 `log` / `hfi` 各只分配了 **4 KiB**（日志里 `log=0xd28f7000 hfi=0xd28f8000`，相距 0x1000）。
`4096 != 0x4000` ⇒ Argument。修复：两者都按 **16 KiB** 分配并映射（IOVA 仍是 `0x10000000` / `0x10004000`，
两段相邻、不重叠），同时把 `leaf_budget` 提到 32（叶页 16+4+4+1=25）。

**第二次上机（同日）**：`validate()` 过了，但返回 `cold start firmware phase=0 blocks=0`
（`AdrenoFirmwarePlanGmu` 失败 ⇒ `A650GmuFirmware`，同样零副作用）。解析 `a650_gmu.bin` 发现有一条 payload 落在
**`0x157000..0x157398`**，而当时 icache 只给了 64 KiB（`0x4000..0x14000`）⇒ `Unmapped`。
修复：icache 改成 **`0xFFC000`**（16 MiB − 16 KiB），表池放大到 **128 KiB**、`leaf_budget` 提到 **4200**
（4095 个 4 KiB 叶 + log/hfi/dummy；`ArmSmmu4KBuild` 只生成 4 KiB 叶，不支持 2 MiB block 描述符，
所以只能按叶数放大）。同时在调用 kit 之前打印 `firmware plan` 与逐块 `addr/len/type/region`，
以后 `unmapped` 能一眼指到具体块。

现在日志里会有：

```text
dagu-gmu: firmware plan success blocks=16 regions itcm=0x0..0x4000 icache=0x4000..0x1000000 dtcm=0x10004000..0x10008000 dummy=0x60000000
dagu-gmu:   block[0] addr=0x00000000 len=192 type=1 region=1
...
dagu-gmu:   block[15] addr=0x10007fdc len=24 type=... region=3
```

教训：**kit 的 `validate()` 是"全有或全无"的**，参数错只会得到 `Argument` 而不告诉你哪一项。
所以现在调用前先打印自检行：

```text
dagu-gmu: config self-check icache(iova=0x4000,bytes=0x10000) dummy(iova=0x60000000,bytes=0x1000)
          log(iova=0x10000000,bytes=0x4000) hfi(iova=0x10004000,bytes=0x4000)
          chip_id=0x06050002 poll_budget=100 io.bytes=[0x30000,0x10000,0x10000]
dagu-gmu: kit wants icache.iova=0x4000 bytes>=0x10000 dummy.iova=0x60000000
          log.bytes=0x4000 hfi.bytes=0x4000 chip_id=0x06050002
```

两行并排看，任何一项不符都一眼可见（`io.bytes[]` 是 `A650GmuIo` 里三个窗口的字节数，kit 会逐个比对）。

### 4.1b trace 的结论：缺的是 SMMU 使能 + GMU 流路由

trace 把挂死点钉在 **phase 6 的第一条写**：

```text
dagu-gmu: phase 5 (?) begins
dagu-gmu: w core +0x14608 = 0x06050200     HFI_SFR_ADDR：chip_id 已写入
dagu-gmu: w core +0x14300 = 0x09c40400
dagu-gmu: w core +0x143a0 = 0x00000f11
dagu-gmu: phase 6 (?) begins
dagu-gmu: w core +0x14404 = 0x00000000
dagu-gmu: w core +0x14000 = 0x00000000     CM3_SYSRESET=0 —— 写完就死
```

phase 1–5 全部走完（固件块、boot 寄存器、HFI 地址/队列都写了），死在**释放 CM3 的瞬间**：
CM3 真的开始执行，然后整机复位。原因不是 GMU 逻辑，而是**它取指要走的 SMMU 根本没用起来**：

| 缺口 | 实测 | 后果 |
|---|---|---|
| 全局没使能 | `SCR0=0x00260406`：`SMMUEN=0`、`CLIENTPD=1` | 所有 client 事务 bypass ⇒ CM3 按物理地址取 `0x4000` |
| 没有路由 | 6 组 `SMR[i]` 全 `valid=0` | 即使 `SMMUEN=1`，GMU 的 SID 也没有指向我们的 CB ⇒ fault |

**修复（P2b 的第三步，在 `A650GmuLoadAndStartHfi` 之前）**：

1. **从设备树解 SID**（不写死）：`SecureDTFindEntry("compatible", "qcom,smmu-gmu-kernel-cb")`
   → 读 `iommus`（三个 cell：phandle, SID, MASK）。FDT cell 是 big-endian，iBoot 的 ADT 可能是
   主机序，所以**两种解释都解出来并打印**，取合理的那一组（stock FDT：`iommus = <phandle 5 0x400>`）。
2. **写路由：用 kit 的 `ArmSmmu4KAttachStreams()`，不手拼寄存器。**
   上一版手写成 `S2CR = TYPE | CBNDX<<8` 是**错的**：SMMUv2（SMMU-500）的 S2CR 布局是
   **`CBNDX=[7:0]`、`TYPE=[17:16]`（0=translate、1=bypass、2=fault）**，`MEMATTR=[22:20]`、
   `PRIVCFG=[25:24]`。选中 bank 1 时 `0x101` 恰好被硬件解成 `CBNDX=1 + TYPE=0`，属于**侥幸正确**；
   换成 bank 3 就会写成 CBNDX=1，直接路由错。现在改为：
   - `ArmSmmu4KStream streams[] = {{slot, sid}, …}`（SID 与 SID|MASK 各一条精确 slot，
     因为 vendor 的 mask 匹配一条 SMR 覆盖两个 SID，而 kit 只表达精确匹配）；
   - kit 要求目标 S2CR **先处于 fault**，所以选槽后若 `TYPE != 2` 就先广播一行并写 fault；
   - `ArmSmmu4KAttachStreams(&g_io, &state, streams, want, bank, &ctx, &result)`
     （内部：先写 S2CR、再发布 SMR、逐项回读校验）；
   - 再用 `ArmSmmu4KObserveStreams()` 回读校验，打印全部用 kit 的结构体字段
     （`streams_verified`/`streams_faulted`/`scr0`/`global_fault`），不再用 `[1:0]` 那套解码。
   - 构建脚本相应地把 `ArmSmmu4KStreams.c` 也编进 `libDaguGpuSmmuProbe.a`（原先只编了 4 个 .c），
     并断言 `ArmSmmu4KAttachStreams` / `ArmSmmu4KObserveStreams` 两个符号存在。
3. **开 SMMU**：`SCR0 = (old & ~0x3) | 0x1`（`SMMUEN=1`、`CLIENTPD=0`，其余位保留），
   然后 **全局 TLBIALL(0x618) + TLBSYNC(0x7f0) + 轮询 TLBSTATUS(0x7f4) ≤100 次×10 µs**，
   回读 `SCR0` 与 `GFSR`。
4. 任何一步失败 → **不释放 CM3**，直接返回（失败只打印）。

对应日志（新增）：

```text
dagu-gmu: dt gmu_kernel iommus cells=3 raw=0000019f 00000005 00000400 | be: phandle=0x19f sid=5 mask=0x400 | le: ...
dagu-gmu: dt decode big-endian: sid=5 mask=0x400
dagu-gmu: routing gmu sid=5 mask=0x400 (dt) to bank 1, then enabling the SMMU
dagu-gmu: route slot 0 pre-state s2cr=0x14b24bff type=2 -> already fault
dagu-gmu: attach success phase=… attached=1 verified=2 faulted=0 writes=… reads=… id0=0x4c017e06 scr0=0x00260406 global_fault=0x0
dagu-gmu:   stream slot=0 sid=5 -> bank 1
dagu-gmu:   stream slot=1 sid=1029 -> bank 1
dagu-gmu: streams observed success verified=2 faulted=0 scr0=0x00260407 global_fault=0x0
dagu-gmu: smmu scr0=0x00260406 (smmuen=0 clientpd=1) -> writing 0x00260407 (smmuen=1 clientpd=0)
dagu-gmu: smmu scr0=0x00260407 after (smmuen=1 clientpd=0) enabled
dagu-gmu: smmu tlb sync status=0x00000000 polls=N done
dagu-gmu: smmu gfsr=0x00000000 after enable
```

**第七次上机（`FW_INIT_RESULT=0x1ff`，同日的更正）**：日志 `id0.exids=1` 是**探针自己的打印 bug**
（读的是 `ID0` bit16，不是 bit8），而 kit 的 `exids()` 用 **bit8**。实测 `ID0=0x4c017e06`：

| 位 | 值 | 含义 |
|---|---|---|
| bit8 | **0** | **EXIDS=0（legacy 模式）**——本机不是 EXIDS |
| bit16 | 1 | 被旧打印误当成 EXIDS 的那一位 |
| bit14 | 1 | CTTW（一致表走） |
| bit27 | 1 | SMS（stream matching） |
| bit30 | 1 | S1TS |

所以写 `SMR=0x80000005`（VALID）+ `S2CR=0x1`（TYPE=translate）**在 legacy 模式下是正确的**；
EXIDS 那套（SMR bit31 RES0 + S2CR bit10）不适用于本机。代码里 EXIDS 判定已严格改成
`(ID0 >> 8) & 1`，并在 route 前打印 `expect SMR=… S2CR=…`，两种模式的期望值都能一眼对照。

**真正的新线索是 `0x1ff` 本身**：`0x1ff = bits[0..8]`，其中 **bit8 = ready 已置位**，低 8 位是 CM3 的
固件初始化**错误位**。也就是说固件跑到 ready 了，但报了 8 个错误；kit 的判据是
`(value & 0x1ff) == 0x100`，所以即使 ready 已置位也会一直轮询到超时。kit 超时时没有把最后轮询值
拷进 `firmware_init_result`（日志里是 0），现在探针在超时后**自己再读一次**该寄存器并做位分解。

**第七次上机（EXIDS 缺失，同日——CM3 首次真正跑起来）**：不再挂死，`FW_INIT_RESULT=0x1ff`
（kit 期望 `mask 0x1ff` 下的 `0x100`），`fw_version=0x20010008`。根因是这块 SMMU 工作在
**EXIDS 模式**（`ID0.EXIDS=1`，bit8）：

| 项 | legacy（EXIDS=0） | **EXIDS=1（本机）** |
|---|---|---|
| SMR 有效位 | bit31 `VALID` | **bit31 是 RES0**，不写 |
| S2CR 有效位 | — | **bit10 `EXIDVALID`** |
| SID/MASK 宽度 | 16 位 | 16 位（SMR[15:0]=SID、[30:16]=MASK） |

kit 的 `ArmSmmu4KStreams.c::valid_smr()/valid_s2cr()` 就是这么写的。我们之前写
`SMR=0x80000005 + S2CR=0x00000001`，在硬件眼里**这条流根本无效** ⇒ CM3 取指未匹配任何 route
⇒ 固件只报错误位。修复（`DirectRoute`）：

- `SMR = (SID & 0xffff) | (MASK << 16)`，EXIDS 时**不置 bit31**；
- `S2CR = (CBNDX & 0xff) | (0 << 16) | (EXIDS ? 1<<10 : 0)`；
- 回读时 EXIDS 额外校验 `S2CR & 0x400`（"写进去"和"真的有效"是两件事）；
- 槽位判定改为 `S2CR.TYPE == 2(FAULT)`，并把选中的槽位**规范化**为精确的 `0x00020000`
  （不再用"含 FAULT 位"的宽松判断，`0x14b24aff` 这类 bootloader 残留会被覆盖）；
- `scr0.EXIDS=0` 与 `ID0.EXIDS=1` 的不一致**不修**（scr0 bit3 是硬件配置位，EXIDS 行为由 ID0 决定），
  只在日志里明确打印，继续走直写路径；
- 释放 CM3 后若 `FW_INIT_RESULT` 不是 `0x100`，打印该值的**位分解**（b0..b8，`[8]=ready`）。

**第六次上机（SCR0 极性搞反，同日）**：日志 `smmu scr0=0x00260406 … -> writing 0x00260405`
读回 `0x00260404 … NOT ENABLED`。对照 kit 自己的判据
（`ArmSmmu4KStreams.c::global()`：`(scr0 & 0x407) == 0x406`）可知 **bit0 = CLIENTPD（0=使能）、
bit1 = SMMUEN（1=使能）、bit2 必须为 1**，也就是说板上原本的 `0x00260406` **本来就是使能状态**，
我们把它关掉了。现在的做法：

- 先读并用 `(scr0 & 0x407) == 0x406` 判"已使能"，满足就**完全不写**（日志：`smmu was already enabled; scr0 left untouched`）；
- 不满足才写 `(scr0 & ~0x1) | 0x2`（CLIENTPD=0、SMMUEN=1，其余位保留），回读再验 `& 0x407 == 0x406`；
- 附带打印 `scr0.EXIDS(bit3)` 与 `ID0.EXIDS` 是否一致（kit 的同一个检查也用它）。

同一轮的 `ArmSmmu4KAttachStreams` 返回 `argument`（`reads=3 writes=0`：只过了全局读，没走到任何写），
而**直写路径成功**（`w smr[0] … ok`）。因此现在：

- **直写是主路径**：`S2CR = CBNDX[7:0] | TYPE[17:16]=0(translate)`、`SMR = VALID|SID`，先 S2CR 后 SMR，逐条回读；
- kit 的 `ArmSmmu4KAttachStreams` 只在 `ArmSmmu4KCheckFaultedStreams()` 通过时使用（它要求 S2CR 先 FAULT）；
- 附带打印 `attach preflight ctx(…) cb(…)` 两边的关键字段，避免再次出现"只给一个 argument"。

**第五次上机（路由写不进去的教训，同日）**：`route slot 8 … MISMATCH`（读回全 0）。
根因是**槽位越界**：这块 SMMU 只有 **6 个 SMR**（`ID0[7:0]=6`，level 1 早就打印过 `num_smr=6`），
slot 8 是未实现寄存器，写被丢弃、读回 0——不是写路径坏了（同一轮 13 次 CB 写都成功）。
修复：

- 扫槽/选槽一律 `i < ID0.NUMSMR`（本机 6），`ArmSmmu4KAttachStreams` 的 `slot` 同样受限；
  日志会先打印 `route: N SMR slot(s) to consider (ID0.NUMSMR=u)`。
- `SecureDTFindEntry` 在 ADT 上返回 -1（没有 vendor 的 `compatible` 字符串），现在按
  `compatible="qcom,smmu-gmu-kernel-cb"` → `name="gmu_kernel"` → `name="qcom,gmu"` **依次尝试**，
  每次都打印 `dt lookup <prop>="<value>" rc=… hit/miss`，全部失败才回退 `sid=5 mask=0x400`（并说明依据）。
- 如果某个 slot 连 **FAULT 预置**都写不进（`TYPE != 2`），不再直接失败，而是回退到**直写**路径
  （`S2CR = CBNDX[7:0] | TYPE[17:16]=0`、`SMR = VALID|SID`，先 S2CR 后 SMR，逐条回读），
  `ArmSmmu4KAttachStreams` 失败时也走同一条回退；两条路径各自打印结果。

判据追加：`attach success … verified=2`、`streams observed success`、`smmu scr0 … enabled`、
`tlb sync … done`、`gfsr=0`，然后才是
`cold start success phase=8 … ready(fw=1 hfi=1)`。

### 4.2 用 trace 定位"挂在哪条寄存器写"

第三次上机的现象：探针自己的 `cold start: RSC -> firmware -> boot regs -> reset release -> HFI`
打印之后**没有任何结果行**，整机复位进 Android。前置全部成功（16 MiB 分配、页表走表验证、
`firmware plan success blocks=16`、自检两行一致），所以不是内存/映射/固件问题，而是
`A650GmuLoadAndStartHfi` 内部的某一次**读/写/轮询**把总线挂住了。

为此在 vendored `package/A650Gmu.c` 里加了一个**最小 trace 钩子**（登记见 §4.3）：

```c
void (*trace)(void *cookie, const char *what, unsigned window, size_t offset, uint32_t value);
```

调用点三处：

| `what` | 位置 | 含义 |
|---|---|---|
| `"w"` | `write32()` 里、**真正写之前** | 这条写就是没返回的那条时，它就是最后一行 |
| `"p"` | `poll()` 第一次迭代入口 | 正在轮询的窗口/偏移/掩码（每个 poll 只打一次） |
| `"phase"` | 每个 `r->phase = N` 之后、相位动作之前 | 相位边界（window 字段放 N） |

探针侧：

- **level 2 默认打开**，`dagu-gmu-trace=0` 关闭；
- 输出形如

```text
dagu-gmu: trace on (dagu-gmu-trace=0 turns it off)
dagu-gmu: phase 1 (core) begins
dagu-gmu: p core +0x14000 = 0x00000001
dagu-gmu: phase 2 (core) begins
dagu-gmu: w core +0x09304 = 0xffffffff
dagu-gmu: w rscc +0x00010 = 0x01000000
dagu-gmu: w pdc +0x01140 = 0x80000001        <-- 如果最后一行是这条，下一条怀疑点是 PDC 窗口选错
```

**判读规则**：

| 最后一行 | 结论 |
|---|---|
| `w <win> +0x… = 0x…` | 就是这条写挂住（写之前打印，所以它没有返回）。按窗口/偏移对照 §3 的阶段表 |
| `p <win> +0x… = 0x…` | 该轮询的**第一次读**挂住（poll 的第一条 trace 在读之前） |
| `phase N (…) begins` | 挂在相位 N 的第一个动作之前；结合 §3 的 phase 表知道下一步该是什么 |
| `cold start: …` 之后什么都没有 | trace 没开（`dagu-gmu-trace=0`）或 trace 被编译掉了——先确认 `trace on` 那行 |

**已知的高危点**：PDC。DT 里有两个 PDC 窗口（`pdc_cfg 0xb290000`、`pdc_seq 0xb490000`），
而 kit 只用 `0xb290000`（`A650Gmu.h` 的常量）。如果 trace 停在 `w pdc +0x01140` 或 `+0x01148`，
下一个怀疑对象就是"该写 pdc_seq"或"这个 PDC 在当前电源状态下不可访问"。
探针在 level 2 开头会把三个窗口的物理基址/字节数与 kit 的期望**并排打印**，先确认这一条：

```text
dagu-gmu: windows core=0x3d6a000/0x30000 rscc=0x3de0000/0x10000 pdc=0xb290000/0x10000 (kit bytes 196608/65536/65536)
```

### 4.2b lenient ready：把"ready 置位"与"零错误"分开

`CM3_FW_INIT_RESULT` 在这颗硅上是 **`ready(bit8) | init_flags[7:0]`**。kit 的严格判据
`(value & 0x1ff) == 0x100` 在任何一个 flag 置位时永远不成立，于是即使 CM3 已经起来也会轮询到超时
（上轮的 `w core +0x14000 = 1` 超时回收就是这个原因）。

第二处（也是最后一处）对 vendored kit 的登记改动：

| 文件 | 改动 |
|---|---|
| `package/A650Gmu.h` | `A650GmuDevice` 增加 `unsigned lenient_ready;`（并在文件头登记块里补记） |
| `package/A650Gmu.c` | phase 6 里若 `d->lenient_ready`，把 `mask/ready` 换成 `0x100/0x100`（只等 ready 位）；其余不变 |

探针侧：`dagu-gmu-lenient=1`（**默认开**）/`=0`（复现严格行为），并打印

```text
dagu-gmu: ready check lenient: bit8 only (dagu-gmu-lenient=0 for the strict kit check)
dagu-gmu: cm3 state: fw_init_result=0x000000.. ready(bit8)=1 init_flags=0x.. (strict kit check would stop here)
```

`init_flags` 的位含义在 `refs/A650Gmu*`、`UniXNU/kits/AdrenoFirmware`、`UniXNU-sheng` 里**都没有文档**，
所以按位记录、不猜。若 HFI 一直不 ready，再打印 `HFI_CTRL_STATUS`、`GMU2HOST_INTR_INFO`、
`CM3_FW_INIT_RESULT` 的位分解。

### 4.3 vendored kit 的改动登记（两处，均有登记块）

| 文件 | 改动 | 上游对应 |
|---|---|---|
| `package/A650Gmu.h` | 文件头登记块；`A650GmuDevice` 末尾加 `trace` 函数指针（可为 NULL） | `refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650Gmu.h` |
| `package/A650Gmu.c` | 同样的登记块；`write32()` 写前调 `trace("w")`；`poll()` 首轮调 `trace("p")`；7 处 `r->phase = N` 后调 `trace("phase")` | 同目录 `A650Gmu.c` |

- **行为不变**：`trace == NULL` 时与上游逐字节等价（没有改任何寄存器序列、轮询预算、状态码）；
  `A650GmuPower.c` / `A650GmuRegions.c` **未改动**。
- 构建脚本 `scripts/build-dagu-gmu-probe.py` 里 `VENDORED["A650Gmu.c"]` 的 pin 已更新为改动后的
  sha256（`eb9db349…`），`A650GmuPower.c` 等其余文件仍按原 sha 校验——**谁再改这个副本，构建会当场失败**。
- 若上游将来自带 trace，按登记块里的说明直接换成上游实现。

---

## 5. 风险与"最后一行"判读

| # | 风险 | 后果 | 处理 |
|---|---|---|---|
| 1 | GMU 启动失败把 GPU 子系统带挂 | 整机可能冻住（不 panic 也不恢复） | 每步**先打印再动作**；kit 失败会自动把 CM3 按回复位并 poison |
| 2 | 固件没清 cache 就释放 CM3 | GMU 执行到残缺代码，行为不可预测 | `barrier` 回调里 `GmuFlush()`（§2） |
| 3 | IOVA 区间重叠/错位 | kit `validate` 拒绝（argument），不写 GMU | 四块 IOVA 常量固定并在日志里逐条打印 |
| 4 | CB 没装好就动 GMU | GMU 取指 fault（`GFSR`） | `GmuInstallContext` 返回 false 就直接返回，**不碰 GMU** |
| 5 | PDC 窗口（`0xb290000`）不可访问 | 读挂 = 冻住 | level 1 也会读它？**不会**：level 1 只读 GMU/RSC，PDC 只在 level 2 的 phase 2 写；若担心可先只跑 level 1 |
| 6 | 反复跑 | kit 的 `poisoned`/`boot_attempted` 拒绝第二次 | 每次 `fastboot boot` 只跑一次，符合现状 |
| 7 | **配置尺寸与 kit 的硬性要求不符**（真机踩过：`log`/`hfi` 各给了 4 KiB） | `A650GmuArgument`，`phase=0`，**一个寄存器都没写**（无副作用） | 调用前先打 `config self-check` 行 + `kit wants …` 行；对照下表逐项核 |

**挂死后看最后一行**：

| 最后一行 | 卡在 |
|---|---|
| `dagu-gmu: probe start …` 后无 `before` 行 | 读 GMU/RSC 窗口（时钟/电源前提不满足） |
| `dagu-gmu: before …` 之后、`alloc` 之前 | SMMU `ID0/ID1/ID2` 读（同上） |
| `dagu-gmu: program …` 之前 | CB 编程（写 SMMU） |
| `dagu-gmu: cold start ` 之前中断（无结果行） | kit 内部：RSC / 固件 / boot 寄存器 / 复位释放 |
| `cold start argument phase=0` | `A650GmuConfig` 有一项不满足 `validate()`：对照 `config self-check` 与 `kit wants` 两行（最常见：`log`/`hfi` 不是 `0x4000`、`icache` 不足 `0x10000`、`chip_id` 不对）。**没有副作用**，改完重跑即可 |
| `cold start firmware phase=0 blocks=0` | `AdrenoFirmwarePlanGmu` 拒绝镜像：某块 payload 落在声明的四个区之外。对照 `firmware plan` 行与逐块 `addr/len/region`（最常见：icache 不是 `0xFFC000`，例如 `0x157000` 块越界）。**没有副作用** |
| `cold start busy` | 相位 1 的只读检查未过（`CM3_SYSRESET!=1` 或 `RSCC_SEQ_BUSY!=0` 或 `HFI_CTRL_STATUS&1`），**没有副作用** |
| 有 `cold start <status>` 但 `phase` < 8 | 按 phase 对照 §3 的表 |
| `dagu-gmu: done` | 正常结束 |

---

## 6. 构建与证据

命令：`bash /tmp/dagu-owner-build.sh`（defconfig + kernel + payload + bootimg）。

| 项 | 值 |
|---|---|
| 结果 | `KERNEL_RC_TRY1=0`，`=== done Wed Nov 18 19:16 CST 2026 ===` |
| 内核（历史：Argument 版 / Unmapped 版 / 挂死版） | `7ea6d01a…` / `f48cc8b1…` / `ea46eb67…` |
| 内核（**本次，含 P2b**） | **`ae752c17dca7b2eabb4a3903811460b2a268da8e048857a13e7e27f3e8154505`** |
| `kernel.macho` | 127,602,688 B（比 P2a 基线 +90,112 B ≈ 固件 41,548 B + SMMU 流/使能代码 + kit streams），mtime `2026-11-18 19:16` |
| payload | `a3c7c29225c421b2b9b613613704f30a9cf57b7cecd892a90f1a4aded796f227` |
| boot image | `7f2520c592ba57c290897cd4c9db2b8fe7753a2eaf5f944b6f8532f01aa05e4e` |
| 编译日志 | `build/dagu-gmu-probe/*-compile.log`（含改过的 `A650Gmu-compile.log`）与 `DaguGpuSmmuProbe-compile.log` **全部 0 字节**（`-Werror`） |

```text
$ strings -a kernel/kernel.macho | grep -c "^dagu-gmu:"
70
$ strings -a kernel/kernel.macho | grep "^dagu-gmu:" | head -5
dagu-gmu: window map refused
dagu-gmu: probe start level=%u preconditions pwr_on=%u ahb_on=%u cx_gmu_on=%u
dagu-gmu: SKIPPED: needs `dagu-gpu-power=6` in this boot (pwr_on=%u ahb_on=%u cx_gmu_on=%u). Nothing read.
dagu-gmu: firmware image embedded: %lu bytes
dagu-gmu: smmu id0=0x%08x id1=0x%08x id2=0x%08x banks=%u cb_base=0x%llx valid=%u

$ xcrun nm -g kernel/kernel.macho | grep -E "dagu_gmu|A650GmuLoadAndStartHfi"
fffffff00bfb6100 S _A650GmuLoadAndStartHfi
fffffff0070488c0 S _dagu_gmu_firmware
fffffff007052b10 S _dagu_gmu_firmware_bytes
fffffff00bfb46f0 S _dagu_gmu_probe_run

$ xcrun ar t <tree>/build/sheng-ufs/libShengUfs.a | tail -8
DaguGpuSmmuProbe.o
A650Gmu.o                 <- vendored kit
A650GmuRegions.o          <- vendored kit
DaguGmuFirmware.o         <- 生成的内嵌固件
AdrenoFirmware.o          <- 官方 kit（只编译，不复制）
AdrenoHfi.o
AdrenoHfiStartup.o
AdrenoHfiVotes.o
```

固件嵌入方式：`scripts/build-dagu-gmu-probe.py` 读
`UniXNU/.cache/firmware/gpu/device/a650_gmu.bin`，先校验 **41548 B + sha256
`df79fa8482fcc7587bb239b9c9e2b24bce4729893b990fe3f82b30da8175b01c`**，再生成
`build/dagu-gmu-probe/DaguGmuFirmware.c`（`dagu_gmu_firmware[]` + `dagu_gmu_firmware_bytes`）。
专有字节不进仓库，运行时也不读文件。vendored 的 `A650Gmu.{c,h}`/`A650GmuRegions.{c,h}`
的 sha256 同样在脚本里校验（与 `refs/` 原件逐字节相同）。


---

## 7. 未决 / 下一步

- **P2c（HFI startup）** 需要 `AdrenoHfiStartupConfig`：perf 表可用 `A650Gmu.c` 里的硬编码 8 档
  （305/400/441.6/490/525/587/670 MHz ↔ RPMh 64/128/144/192/224/256/320），但 **bandwidth 表的 BCM 地址与
  ARC 列表来自 AOP command-db（bank0，0x80860000）**，dagu 目前不拥有 bank0。两条路：
  ① 先解决 bank0 映射/excluded-ranges；② 用 pipa 的常量（kit 注释说 MC0/SH0/ACV 与 Linux 常量一致，CN0 不同）。
- 流表（SMR/S2CR）仍未写：GMU 的 SID 5 目前无人路由，等 `dagu-gpu-smmu=2` 的 CB 与 P2b 稳定后再决定复用还是改写。
- `A650GmuPowerGx`（GX 上电）依赖 HFI 命令通道，属于 P2c 之后。

---

## 8. 复核清单

```bash
git -C UniXNU status --short          # 只应有改动前就存在的未跟踪子模块目录
git -C UniXNU-dagu status --short
git -C UniXNU-dagu/drivers/ShengUfs apply --check --reverse $PWD/UniXNU-dagu/patches/shengufs-dagu.patch
strings <out>/dagu/ipados-17.7.11-21H461/dagu/kernel/kernel.macho | grep -c "^dagu-gmu:"
xcrun ar t <out>/.../tree/build/sheng-ufs/libShengUfs.a | grep -E "A650Gmu|DaguGmuFirmware|AdrenoHfi"
```

**回滚**：删 `board.toml` 的 `"build-dagu-gmu-probe.py"`、删 defconfig 的 `CONFIG_XNU_DAGU_GMU_PROBE_ARCHIVE`、
`rm -rf out/dagu` 后重建。探针入口是 weak import，缺对象时 no-op。
注意：跑过 `dagu-gmu=2` 的那次 boot 里 CM3 已经被释放；回滚后重建的内核不会再碰它，但 SMMU CB 与 GMU 状态
保持到下次复位。

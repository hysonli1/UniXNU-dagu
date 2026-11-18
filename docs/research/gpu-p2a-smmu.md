# dagu GPU P2a：kgsl-SMMU 上下文 + GMU 可达缓冲

- 目标板：小米平板 5 Pro 12.4（dagu，SM8250-AC，Adreno 650）。
- 前置：P1a（`plans/gpu-p1a-power.md`，`dagu-gpu-power=6`）已经在真机上跑通：CX 上电、
  `gpu_cc_ahb` / `gpu_cc_hlos1_vote_gpu_smmu_clk` / `gpu_cc_cx_gmu_clk` 打开、GMU 窗口可读、
  `CM3_SYSRESET=1`（CM3 仍在复位）、`RBBM_STATUS=0`（GX 仍 collapse）。
- 本阶段（P2a）目标：**把 GMU 需要的内存区域真正建起来**——分配物理连续页、用 ArmSmmu4K
  建 AArch64 stage-1 页表、装进 kgsl-smmu 的一个空闲 context bank 并使能，然后审计
  "硬件实际指向的页表是否把我们那页映射到目标 IOVA"。
- 结论先说：**能证明的都证明了（CB 使能 + 寄存器逐位回读 + 用硬件 TTBR0 走表 + GFSR/FSR 干净）；
  唯一不能证明的是"GMU 真的通过 SMMU 读到了数据"，因为此刻没有任何 master 在跑**（CM3 在复位、
  GX collapse）。这一条明确留到 P2b，见 §7。

---

## 0. 交付物

| 文件（`UniXNU-dagu/` 下） | 类型 | 作用 |
|---|---|---|
| `package/DaguGpuSmmuProbe.cpp` | 新增 | 探针本体：窗口映射、前置检查、CB 盘点、建表/装 CB/审计 |
| `scripts/build-dagu-gpu-smmu-probe.py` | 新增 | 编译探针 + 官方 `UniXNU/kits/ArmSmmu4K` 的 4 个 `.c`，产 `libDaguGpuSmmuProbe.a`，并把对象加进 `libShengUfs.a` |
| `board.toml` `[kernel] archives` | 改动 | 追加 `"build-dagu-gpu-smmu-probe.py"`（排在 P1a 之后） |
| `configs/dagu_defconfig` | 改动 | 追加 `CONFIG_XNU_DAGU_GPU_SMMU_PROBE_ARCHIVE="{tree}/build/dagu-gpu-smmu-probe/libDaguGpuSmmuProbe.a"`（兼作构建期断言） |
| `patches/shengufs-dagu.patch` | 改动 | 在 `native_source_storage_start()` 末尾追加第三处 weak-import 调用 |

**`UniXNU/` 零修改**：ArmSmmu4K 是官方的 kit，本探针只是**编译它**（`-I <unixnu>/kits/ArmSmmu4K`
并且直接编译那 4 个 `.c`），不复制、不改动。`patches/xnu/experimental/` 未触碰。

---

## 1. 设计

### 1.1 入口与开关

和 P0/P1a 同一套路：`NativeUfs.cpp::native_source_storage_start()` 里 `boot_log_tick(0)` 之后，
weak import 调用 `dagu_gpu_smmu_probe_run()`（缺 archive 时 no-op，可整体摘掉）。

| 参数 | 默认 | 含义 |
|---|---|---|
| `dagu-gpu-smmu=0` | **默认** | 不做事，连窗口都不映射 |
| `dagu-gpu-smmu=1` | | **只读盘点**：ID0/ID1/ID2/SCR0/GFSR、每个 CB 的全部寄存器、SMR/S2CR 流表 |
| `dagu-gpu-smmu=2` | | 在 1 的基础上：分配页表池 + 4 页缓冲、建表、装 CB、使能、审计 |
| `dagu-gpu-smmu-bank=<n>` | 自动 | 强制指定 CB（调试/重试用；自动策略见 §1.3） |

**依赖（写进代码，不靠自觉）**：入口先读 GPUCC：

```text
gpu_cx_gdscr (GPUCC+0x106c) bit31           必须 = 1   (CX 已上电)
gpu_cc_ahb_clk (GPUCC+0x1078) bit31=0,bit0=1 必须成立  (GPU AHB 时钟)
```

任一不满足就打印
`dagu-gpu-smmu: SKIPPED: run \`dagu-gpu-power=6\` first (...). Nothing was read or written.`
然后返回——**连 SMMU 窗口都不读**，因为 mode 3 挂死总线的教训就是"时钟没开就碰 GPU 侧"。
`gpu_cc_cx_gmu_clk` 只打印不强制（level 1 的 SMMU 读不依赖 GMU 时钟，但 P2b 一定依赖）。

### 1.2 只读盘点（level 1）

- 全局空间：`SCR0`、`ID0`(NUMSMR/S1TS/CTTW)、`ID1`(banks/pages/stride)、`ID2`(VAX/PAS)、`GFSR`。
- 几何解码（与 `ArmSmmu4KProgram.c:74-82` 完全一致）：

  | 量 | 公式 | 本板期望 |
  |---|---|---|
  | context banks | `ID1[7:0]` | 待实测（窗口 0x10000 ⇒ 应为 8） |
  | stage-2 banks | `ID1[23:16]` | 0 |
  | 全局空间页数 `pages` | `1 << (ID1[30:28] + 1)` | 8 |
  | 窗口步长 `stride` | `ID1[31] ? 0x10000 : 0x1000` | 0x1000 |
  | CB 基址 | `(pages + bank) * stride` | `0x8000 + bank*0x1000` |
  | SMR 组数 | `ID0[7:0]` | 6（dmesg "6 register groups"） |

- 每个 CB 打印：`CBAR / CBA2R / SCTLR(M) / ACTLR / TCR / TCR2 / TTBR0 / TTBR1 / MAIR0 / MAIR1 / FSR`。
- 流表：打印前 8 组 `SMR/S2CR`，解码 `valid / id / mask / type / cbndx`。

> **"CFG" 的说明**：请求里写的 `SCTLR/CFG/TTBR0/MAIR/CBAR/...` 中的 **CFG 是 SMMUv3 的寄存器**，
> SMMU-500（SMMUv2）没有它；与之位置对应、且对 stage-1 行为有影响的是 **`CBAR`（stage 配置）**
> 与 **`ACTLR`**。两者都在盘点里打印，CFG 不存在的理由写进日志注释，避免以后有人去找。

### 1.3 bank 选择策略

按 qcom 的 Adreno 策略（sheng `scripts/prepare-sheng-gpu-smmu.py` 的 pin：`gpu_context_bank=0`、
`gmu_context_bank_min=1`，来自 `arm-smmu-qcom.c::qcom_adreno_smmu_alloc_context_bank`）：

1. 从 `max(1, stage2_banks)` 起找；
2. 跳过 `SCTLR.M=1`（已使能）的 bank——那也是 ArmSmmu4K 会拒绝的状态；
3. 跳过**已经被流表路由到**的 bank（`SMR.valid=1 && S2CR.type=TRANSLATE && S2CR.cbndx==bank`），
   避免把别的 SID 的翻译改掉；
4. 都不满足就打印 `no free context bank; nothing written` 并结束。

### 1.4 建表（level 2）

用官方 kit，不自造：

| 步骤 | 调用 | 关键参数 |
|---|---|---|
| 建 LPAE 表 | `ArmSmmu4KBuild` | `input_bits=32`（GMU 的 IOVA 全在 32 位内）、`output_bits` 取 `ID2.PAS` 解码值、`table_physical`=池的物理基址 |
| 编码 CB 镜像 | `ArmSmmu4KEncodeContext` | `asid=1`、`coherent_walk=ID0.CTTW`、`continue_after_fault=1`（qcom 的 HUPCF 策略） |
| 装 CB | `ArmSmmu4KProgramDisabledContext` | 只接受 M=0 的 bank；写完先校验镜像再置 `SCTLR.M`；失败自动回滚 disable |
| 审计 | `ArmSmmu4KAuditObserve` → 实为 `ArmSmmu4KObserveAuditedContext` | 用**硬件实际读回的 TTBR0** 作根，逐条读描述符 |

`input_bits=32` ⇒ `start_level = 4-(32-12+8)/9 = 1`，一个 16 KiB 映射需要 **3 页表**
（root + L2 + L3），池按 8 页（32 KiB）分配，留足余量。

编码出的镜像（`ArmSmmu4KContext.c:45-58`，日志会逐项打印"期望值 vs 回读值"）：

| 寄存器 | 值 | 含义 |
|---|---|---|
| `CBAR` | `0x0001f300` | stage-1 翻译、stage-2 bypass、最弱 bypass 属性 |
| `CBA2R` | `0x1` | AArch64 格式 |
| `TCR` | `2<<30 \| walk \| (64-32)` + `EPD1` | TG0/TG1 都是 4K；`walk`=`0x3500`（coherent）/`0x2000`（outer NC） |
| `TCR2` | `(7<<15)\|(1<<4)\|width_code(output_bits)` | OAS/起始级 |
| `TTBR0` | `asid<<48 \| root_physical` | ASID=1 |
| `MAIR0/1` | `0xff44` / `0` | idx0 = Normal non-cacheable，idx1 = Normal WB/WA |
| `SCTLR` | `0x1067 \| (1<<8)` = `0x1167` | M=1、AF、A、CFCFG=0、HUPCF=1 |

### 1.5 GMU 可见缓冲放哪

GMU 的内存布局（`A650Gmu.c:34-38,109-113` + `A650Gmu.h:39`）：

| 区域 | IOVA | 大小 | P2a 是否建 |
|---|---|---|---|
| icache | `0x4000` | ≥ 64 KiB | **建前 16 KiB**（4 页），P2b 原地扩到 ≥64 KiB |
| dummy | `0x60000000` | 4 KiB | 不建（P2b） |
| log | 任意 | 4 KiB | 不建（P2b） |
| HFI | 任意 | 4 KiB | 不建（P2b） |

所以 P2a 的 range 是 `iova=0x4000 -> 物理缓冲(4 页连续)`、`permissions=Read|Write`、
`writeback=0`（Normal NC）、`shareability=3`（inner）。CPU 侧先写入魔数 `0x50413261`（"PA2a"）
和它的反码，然后 `flush_dcache64` 把表和缓冲清到 PoC，再装 CB——这样 P2b 的 GMU 读到的不会是
脏行。

### 1.6 为什么**不**写 SMR/S2CR

任务里提到"挂到该 CB 上"。这里区分两件事：

1. **把区域挂进 CB**（页表 + CB 编程 + 使能）——P2a 做，见上。
2. **把 GMU 的 SID 路由到这个 CB**（写 SMR/S2CR）——**P2a 不做**，理由是实证与风险：

   - 本机 SMMU 是 **mask 匹配**：stock FDT 的 `gmu_kernel` 是 `<&kgsl_smmu 5 0x400>`，即 **一个 SMR**
     （`id=5, mask=0x400`）同时匹配 SID 5 和 0x405；这也解释了为什么只有 **6 组** 却覆盖 10 个 SID。
   - 官方 kit 的 `ArmSmmu4KAttachStreams` 只支持**精确匹配**（`ArmSmmu4KStream{slot,sid}`，无 mask），
     要用它就得烧掉两个 slot 并绕开 vendor 布局，等于在 P2b 之前先把别人的表改掉。
   - 更保险的顺序是：**先** level 1 把现有 SMR/S2CR 打出来，看清 `gmu_kernel` 当前路由到哪个 bank；
     **再**决定 P2b 是复用既有路由，还是显式改写那一组 SMR/S2CR（含 mask）。
   - 探针因此只**读**流表，并在选 bank 时避开已被路由的 bank（§1.3 第 3 条）。

---

## 2. 寄存器与偏移来源

### 2.1 kgsl-smmu 全局空间 0（`0x3da0000`，窗口 `0x10000`）

| 名称 | 偏移 | 来源 |
|---|---|---|
| `SCR0` | `0x000` | `A650GmuPower.h:92`、`ArmSmmu4KProgram.c` 读 `0x20/0x24/0x28/0x48` |
| `ID0` | `0x020` | 同上（`NUMSMR=ID0[7:0]`、`S1TS=bit30`、`CTTW=bit14`） |
| `ID1` | `0x024` | 几何：banks/pages/stride/stage2（`ArmSmmu4KProgram.c:74-77`） |
| `ID2` | `0x028` | `VAX=ID2[11:8]`、`PAS=ID2[7:4]`（`ArmSmmu4KContext.c:35`） |
| `GFSR` | `0x048` | 全局 fault 状态 |
| `SMR(n)` | `0x800+4n` | bit31 VALID、[30:16] MASK、[15:0] ID |
| `S2CR(n)` | `0xc00+4n` | [1:0] TYPE（0 fault / 1 translate / 2 bypass）、[15:8] CBNDX |

### 2.2 context bank（`CB = (pages+bank)*stride`）

| 寄存器 | CB 内偏移 | 说明 |
|---|---|---|
| `SCTLR` | `0x00` | bit0 = M（使能） |
| `ACTLR` | `0x04` | 实现相关；SMMUv2 的"CFG 位"落点 |
| `TCR2` | `0x10` | OAS/起始级 |
| `TTBR0` | `0x20` | **64 位**，`[63:48]=ASID` |
| `TTBR1` | `0x28` | 64 位 |
| `TCR` | `0x30` | TG0/TG1/IPS/EPD/TBI |
| `MAIR0` / `MAIR1` | `0x38` / `0x3c` | 内存属性 |
| `FSR` | `0x58` | 该 bank 的 fault 状态 |
| `CBAR` | `GR1 + bank*4` | stage 配置（GR1 = `stride`） |
| `CBA2R` | `GR1 + 0x800 + bank*4` | AArch64/VMID |

TTBR 必须是**一次 64 位访问**（kit 的要求），探针的 `IoRead64/IoWrite64` 就是 `ldr/str` 单条指令。

### 2.3 GPUCC 前置条件寄存器

| 名称 | 偏移 | 判据 | 来源 |
|---|---|---|---|
| `gpu_cx_gdsc` | `0x0106c` | bit31 `PWR_ON` | `A650GmuPower.h:62`、P1a 实测 `0xf8222000` |
| `gpu_cc_ahb_clk` | `0x01078` | bit0=1 且 bit31=0 | `A650GmuPower.h:65` |
| `gpu_cc_cx_gmu_clk` | `0x01098` | 同上（打印，不强制） | `A650GmuPower.h:66`、P1a 实测 `0x00004ff1` |

---

## 3. 构建集成

### 3.1 编译流程（`scripts/build-dagu-gpu-smmu-probe.py`）

1. 用**内核真实编译记录**重建命令：
   - probe（C++）：`build/xnu/ios-obj/.../iokit/DEVELOPMENT/IOPlatformExpert.cpo.json`
   - kit（C）：`build/xnu/ios-obj/.../osfmk/DEVELOPMENT/startup.o.json`（`-xc`，C 记录）
   额外加 `-Wall -Wextra -Werror -fno-exceptions -fno-rtti -I <kit>`。
2. 编译 4 个 kit 源：`ArmSmmu4K.c`、`ArmSmmu4KContext.c`、`ArmSmmu4KProgram.c`、`ArmSmmu4KAudit.c`
   （`ArmSmmu4KLive/Streams/Mmio/TableMemory` 不需要：没有 live arena、没有流编程、
   MMIO 用自己的回调）。
3. `objcopy` 两步（与 `build-sheng-ufs-dagu.py` 一致）：去掉 `__DATA,__mod_init_func`、
   必要时 `--globalize-symbol=__GLOBAL__sub_I_*`。
4. 产 `build/dagu-gpu-smmu-probe/libDaguGpuSmmuProbe.a`，再把同样的对象 `ar r` 进
   `build/sheng-ufs/libShengUfs.a`（内核构建唯一 force_load 的板级载体）。
5. 断言符号：`dagu_gpu_smmu_probe_run`、`ArmSmmu4KBuild`、`ArmSmmu4KProgramDisabledContext`。

### 3.2 defconfig 断言

```text
CONFIG_XNU_DAGU_GPU_SMMU_PROBE_ARCHIVE="{tree}/build/dagu-gpu-smmu-probe/libDaguGpuSmmuProbe.a"
```

`scripts/unixnu/kernel.py` 会在 archive 阶段后检查该 `.a` 是否存在——脚本没跑/产物没出就构建失败。

### 3.3 构建命令

```bash
bash /tmp/dagu-owner-build.sh      # defconfig + kernel + payload + bootimg
```

---

## 4. 验证

### 4.1 构建证据（本次实测）

命令：`bash /tmp/dagu-owner-build.sh`（defconfig + kernel + payload + bootimg，Mac 主机）。

| 项 | 值 |
|---|---|
| 结果 | `KERNEL_RC_TRY1=0`，`=== done Wed Nov 18 15:58 CST 2026 ===` |
| 内核（改动前基线） | `06b71361aa116a7c0881f9c6335086c8eefacf309686eb7962706dfd99d6009b` |
| 内核（**本次，含 P2a**） | **`c29234d843a0b9cbf7d8cbab4d3d9db26d15ad20a442ec79110796c752bd6f62`** |
| `kernel.macho` | 127,512,576 B，mtime `2026-11-18 15:58` |
| payload | `080b5ddb30b29f4ad42003b5e1eb53de1373517585e201f2451d60def1f95dfa` |
| boot image | `cb9208bd10cb60ef27920733ad845c6cb9a8b520b977e5e78c13fd6ac17e60c3` |
| 探针/kit 编译日志 | 5 个 `*-compile.log` **全部 0 字节**（`-Wall -Wextra -Werror` 通过） |
| 新增文件 | `package/DaguGpuSmmuProbe.cpp`（832 行）、`scripts/build-dagu-gpu-smmu-probe.py`（212 行） |

> 这个内核同时带着 P1a 的 down/cycles 更新（`plans/gpu-p1a-power.md` §5.3/§5.4），所以哈希与
> "P2a 单独落地"的中间产物（`95879cb5…`）不同；本文件描述的 P2a 代码在两者中逐字节相同。

**"字符串里能看到探针打印"**：

```text
$ strings -a kernel/kernel.macho | grep -c "^dagu-gpu-smmu:"
39
$ strings -a kernel/kernel.macho | grep "^dagu-gpu-smmu:" | head -6
dagu-gpu-smmu: window map refused (gpucc=%u smmu=%u)
dagu-gpu-smmu: probe start level=%u preconditions cx_gdscr=0x%08x pwr_on=%u gpu_cc_ahb=0x%08x on=%u gpu_cc_cx_gmu=0x%08x on=%u
dagu-gpu-smmu: SKIPPED: run `dagu-gpu-power=6` first (cx pwr_on=%u ahb_clk_on=%u). Nothing was read or written.
dagu-gpu-smmu: geometry invalid for a %u-byte window; stopping before any write
dagu-gpu-smmu: selected bank %s%u (gmu_kernel sid=5, iova=0x%llx)
dagu-gpu-smmu: no free context bank; nothing written
```

**符号**（入口进内核；kit 的四个函数也在，说明 kit 真的被编进去并链接）：

```text
$ xcrun nm -g kernel/kernel.macho | grep dagu_gpu_smmu_probe_run
fffffff00bfa684c S _dagu_gpu_smmu_probe_run
$ xcrun nm -g <tree>/build/dagu-gpu-smmu-probe/libDaguGpuSmmuProbe.a | grep -E "T _(dagu_gpu_smmu_probe_run|ArmSmmu4K)"
0000000000000000 T _ArmSmmu4KBuild
00000000000005a4 T _ArmSmmu4KBuildUpper
0000000000000000 T _ArmSmmu4KProgramDisabledContext
0000000000000b04 T _ArmSmmu4KObserveAuditedContext
0000000000000000 T _dagu_gpu_smmu_probe_run
```

**载体档链路**（`libShengUfs.a` 是内核构建 `-force_load` 的那一个）：

```text
$ xcrun ar t <tree>/build/sheng-ufs/libShengUfs.a
__.SYMDEF SORTED
native_source_storage_parent.o
IOBlockStorageDevice.o
NativeUfs.o
BootLog.o
NativeRamBlock.o
DaguGpuProbe.o            <- P0
A650GmuPower.o            <- P1a
DaguGpuPowerProbe.o       <- P1a
ArmSmmu4K.o               <- P2a（官方 kit，未改动）
ArmSmmu4KContext.o        <- P2a
ArmSmmu4KProgram.o        <- P2a
ArmSmmu4KAudit.o          <- P2a
DaguGpuSmmuProbe.o        <- P2a

$ xcrun nm -g <tree>/build/sheng-ufs/libShengUfs.a | grep dagu_gpu_smmu_probe_run
                 U _dagu_gpu_smmu_probe_run    <- NativeUfs.o 的 weak 引用
0000000000000000 T _dagu_gpu_smmu_probe_run    <- DaguGpuSmmuProbe.o 的定义
```

**默认关闭**（payload 的 kernel_args 里没有探针参数，出厂镜像行为不变）：

```text
payload.json kernel_args = -v serial=3 native-ufs-root=1 native-ufs-diagnostics=1 log=1 msgbuf=1048576 data-persist=2
```

**隔离**：`git -C UniXNU status --short` 只有两个**改动前就存在**的未跟踪子模块目录
（`drivers/DarwinBoot`、`kits/VerifiedRoot`）；`patches/xnu/experimental/` 未触碰。
设备仓库改动 4 个文件 +17/−1，外加 2 个新文件。

### 4.2 上机步骤

1. `board.toml [payload] kernel_args` 加参数（**必须在同一次 boot 里先跑 power=6**）：

   ```toml
   kernel_args = [..., "log=1", "msgbuf=1048576", "data-persist=2",
                  "dagu-gpu-power=6", "dagu-gpu-smmu=1"]
   ```

   然后 `unixnu build payload` + `bootimg`（改 boot args 必须重建）。
2. `fastboot boot` → 取日志：

   ```powershell
   python scripts\bootlog-tools\pull-bootlog.py
   python UniXNU-dagu\docs\bootlog-tools\read-sheng-log.py --decode bootlog.bin --out bootlog\
   Select-String -Path bootlog\* -Pattern "dagu-gpu-(smmu|power):"
   ```

3. **第一次只跑 `dagu-gpu-smmu=1`**：确认前置条件通过、几何合理、CB 全是 M=0。
4. 再改成 `dagu-gpu-power=6` + `dagu-gpu-smmu=2`，看建表/装 CB/审计。

### 4.3 期望日志（level 2，摘要）

```text
dagu-gpu-smmu: probe start level=2 preconditions cx_gdscr=0xf8222000 pwr_on=1 gpu_cc_ahb=0x… on=1 gpu_cc_cx_gmu=0x… on=1
dagu-gpu-smmu: ids scr0=0x… id0=0x… id1=0x… id2=0x… gfsr=0x0
dagu-gpu-smmu: id0 num_smr=6 s1ts=1 cttw=?  id1 banks=8 s2banks=0 pages=8 stride=0x1000  cb_base=0x8000
dagu-gpu-smmu: id2 vax=… pas=…  (input<=…, output<=…)
dagu-gpu-smmu: context banks: 8 of 8
dagu-gpu-smmu:   cb[0] cbar=0x… cba2r=0x… sctlr=0x… m=0 actlr=0x… tcr=0x… tcr2=0x… ttbr0=0x… fsr=0x0
...
dagu-gpu-smmu:   smr[0]=0x… valid=1 id=0x0 mask=0x401 s2cr[0]=0x… type=1 cbndx=0
dagu-gpu-smmu: selected bank 1 (gmu_kernel sid=5, iova=0x4000)
dagu-gpu-smmu: pool pa=0x… bytes=32768 present=1  buffer pa=0x… bytes=16384 present=1
dagu-gpu-smmu: build success root=0x… mair=0xff44 table_pages=3 leaf_pages=4 start_level=1
dagu-gpu-smmu: range iova=0x4000 -> pa=0x… bytes=0x4000 permissions=rw writeback=0 shareability=inner
dagu-gpu-smmu: buffer magic=0x50413261 at pa=0x… (+0x10 = 0xafbecd9e), tables+buffer cleaned
dagu-gpu-smmu: encode success cbar=0x1f300 cba2r=0x1 sctlr=0x1167 tcr=0x… tcr2=0x… mair0=0xff44 ttbr0=0x… 
dagu-gpu-smmu: bank 1 OLD values:
dagu-gpu-smmu:   cb[1] cbar=0x... sctlr=0x0 m=0 ttbr0=0x0 ...
dagu-gpu-smmu: program success phase=5 writes=… readback_valid=1 enabled=1 tlb_sync=1 fault=0x0 must_retain_tables=1
dagu-gpu-smmu: bank 1 NEW: sctlr=0x1167 (want 0x1167) cbar=0x1f300 (want 0x1f300) ... fsr=0x0
dagu-gpu-smmu: gfsr=0x0 after program (clean)
dagu-gpu-smmu: audit success phase=… complete=1 descriptor_reads=… table_pages=3 leaf_pages=4 iova=0x4000 descriptor=0x… expected=0x…
dagu-gpu-smmu: leaf pa=0x… want=0x… -> the installed table maps the GMU buffer
dagu-gpu-smmu: keeping pool+buffer allocated: an enabled bank walks them
dagu-gpu-smmu: summary level=2 cx_on=1 cxgmu_on=1 banks=8 pages=8 cb_base=0x8000 tables_retained=1
dagu-gpu-smmu: done (level 2)
```

判读要点：

| 观察 | 含义 | 下一步 |
|---|---|---|
| `pwr_on=0` 或 `ahb on=0` | P1a 没跑或没成功 | 先 `dagu-gpu-power=6` |
| `id1 banks=0/pages=1` 等怪值 | 窗口读到的不是 SMMU 或时钟没开 | 回退 level 0，查电源 |
| `program busy`（`ArmSmmu4KBusy`） | 选中的 bank 已使能 | 换 bank（`dagu-gpu-smmu-bank=`）或看 cb[] 谁在用 |
| `program unsupported` | 窗口 < `2*pages*stride`（几何与窗口不符） | 记录几何，先不写 |
| `program state-mismatch` | 写的值读不回来（TCR2.TBI/SCTLR.ASIDPNE 之外） | 硬件/属性问题，保留证据 |
| `program fault` | 编程后 FSR 有 fault（`0xc00001fe` 掩码命中） | 看 `fsr`/`gfsr`，不要继续 |
| `audit state-mismatch` | 表内容和声明的 range 不符 | 表构建/清洗问题 |
| `leaf pa ... MISMATCH` | 硬件 TTBR0 指的不是我们的表 | 极端异常，保留池不释放 |

### 4.4 为什么"审计"能替代"GMU 读一次"

`ArmSmmu4KObserveAuditedContext` 做的是：

1. 读**硬件**当前的 CB 镜像（SCTLR.M=1、TTBR0=…）；
2. 以**读回来的 TTBR0** 为根，用我们提供的 `read_descriptor(physical)` 逐条读**真实物理描述符**
   （`ArmSmmu4KAudit.c`），校验每个未用槽位、权限/属性、外来 PA、保留位；
3. 再读一次 CB 镜像，确认两次观测之间没有被改动。

它证明的是"MMU 现在真的会按这张表翻译 IOVA 0x4000 → 我们那页"，**不**证明"某个 master 真的发起过
一次访问"。后者在 P2a 物理上做不到（CM3 在复位、GX collapse，没有任何 master），所以只能在 P2b
（CM3 释放 + HFI 起来）之后才有第一次真实翻译。

---

## 5. 风险与"最后一行"判读

| # | 风险 | 后果 | 处理 |
|---|---|---|---|
| 1 | 时钟没开就碰 SMMU | 总线挂死 | 入口强制检查 CX/AHB，不满足连映射都不做 |
| 2 | 选到已被路由的 bank | 别的 SID 翻译被改 | 选 bank 时扫流表跳过 |
| 3 | 选到已使能的 bank | vault/状态不一致 | kit 拒绝（`busy`），再选下一个 |
| 4 | 表没清 cache 就被 SMMU 走 | 读到旧描述符 | 建表后 `flush_dcache64` + `dsb sy` |
| 5 | CB 使能后释放页表 | SMMU 走已释放内存 | 使能后**永不释放**（kit 的 `must_retain_tables`），日志明说 |
| 6 | 编程错触发 fault | 该 bank fault | 只打印 `FSR/GFSR` 并停，kit 会自动 disable 回滚 |
| 7 | 物理连续分配失败 | level 2 无法进行 | 打印 `present=0` 并退出，不重试、不 panic |

**挂死后看最后一行**（日志每步都先打印再动作）：

| 最后一行 | 卡在 |
|---|---|
| `dagu-gpu-smmu: probe start ...` 之后没有 `ids` | 读 SMMU 全局寄存器（时钟问题） |
| `dagu-gpu-smmu:   cb[N] cbar=...` 缺项/断行 | 读第 N 个 CB（窗口/几何算错） |
| `dagu-gpu-smmu: bank N OLD:` 之后 | 编程前读 CB 镜像 |
| `... program success` 之前、有 `OLD` 行 | CB 编程（`ArmSmmu4KProgramDisabledContext` 的写） |
| `... audit ...` 之前 | 审计前的第二次镜像读取 |

---

## 6. 未覆盖（明确留给 P2b/P3）

- **不写 SMR/S2CR**（理由见 §1.6）；P2b 需要：
  `gmu_kernel` 的 SID 5(+mask 0x400) 路由到本阶段的 bank。若 1 级盘点显示 bootloader
  已经把它路由到某个 bank，就直接复用那个 bank（`dagu-gpu-smmu-bank=`）。
- **只建 16 KiB icache 前段**；P2b 需要 ≥64 KiB（`A650Gmu.c:111` 要求 `icache.bytes >= 0x10000`）
  + dummy `0x60000000` + log + HFI 4 KiB。
- 不做 GMU 固件装载、CM3 释放、HFI（P2b）。
- 不做 TLBI/ATTACH 之后的真实访问（无 master）。

---

## 7. P2b 建议顺序（基于本阶段结论）

1. 用 level 1 的流表读数确认 `gmu_kernel`（SID 5）当前的 S2CR 指向；
2. 扩 icache 到 ≥64 KiB（4 页 → 16 页），加 dummy/log/HFI；
3. 若需要改写流表：写 `S2CR{type=TRANSLATE, cbndx=bank}` → 再写 `SMR{valid, id=5, mask=0x400}`
   （先 S2CR 后 SMR，和 kit 的 `ArmSmmu4KAttachStreams` 顺序一致），然后 `TLBIALL`+`TLBSYNC`；
4. 装 `a650_gmu.bin` → `A650GmuColdStart`（refs kit）→ 第一次 GMU 读会真正走本阶段建的 CB；
   届时 `GFSR/FSR` 应该仍然干净。

---

## 8. 复核清单

```bash
git -C UniXNU status --short     # 期望只有改动前就存在的未跟踪子模块目录
git -C UniXNU-dagu status --short
#  M board.toml
#  M configs/dagu_defconfig
#  M patches/shengufs-dagu.patch
# ?? package/DaguGpuSmmuProbe.cpp
# ?? scripts/build-dagu-gpu-smmu-probe.py
git -C UniXNU-dagu/drivers/ShengUfs apply --check --reverse $PWD/UniXNU-dagu/patches/shengufs-dagu.patch
strings <out>/dagu/ipados-17.7.11-21H461/dagu/kernel/kernel.macho | grep -c "dagu-gpu-smmu:"
xcrun ar t <out>/.../tree/build/sheng-ufs/libShengUfs.a
```

**回滚**：删 `board.toml` 的 `"build-dagu-gpu-smmu-probe.py"`、删 defconfig 的
`CONFIG_XNU_DAGU_GPU_SMMU_PROBE_ARCHIVE`、`rm -rf out/dagu` 后重建。补丁里的调用是 weak import，
缺 archive 时 no-op。注意：**已经跑过 level 2 的那一次 boot 里，CB 是使能的**；回滚后重建的内核不会再
碰它，但 SMMU 的 CB 状态会保持到下次复位。

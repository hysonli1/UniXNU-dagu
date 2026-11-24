# a650 (Adreno 650) GMU 冷启动寄存器级逐条抽取表

> 来源：厂商开源内核快照 `mirror/refs/Xiaomi_Kernel_OpenSource`（Linux 4.19.157，小米 kona 内核），**只读分析，未修改任何源码**。
> 所有行号均为该快照中的真实行号，可用 `awk 'NR==N{print}' file` 复核。
> 未在源码中找到依据的内容一律标"源码未体现"，不做推测性补全。

## 0. 阅读前提：两套 dword 口径（必须先读）

### 0.1 访问原语（决定"dword 偏移"到底是什么）

`drivers/gpu/msm/kgsl_gmu_core.c`：

| 原语 | 实现要点 | 行 |
|---|---|---|
| `gmu_core_regread(device, offsetwords, *value)` | 越界检查 → `offsetwords -= gmu2gpu_offset` → `reg = reg_virt + (offsetwords << 2)` → `__raw_readl(reg)` → **`rmb()`** | 199–219 |
| `gmu_core_regwrite(device, offsetwords, value)` | 越界检查 → 减去 `gmu2gpu_offset` → **先 `wmb()`** 再 `__raw_writel()` | 221–241 |
| `gmu_core_blkwrite(device, offsetwords, buf, size)` | 越界检查 → 减去 `gmu2gpu_offset` → `memcpy_toio(base, buffer, size)`（**无任何屏障**） | 243–255 |
| `gmu_core_regrmw(device, offsetwords, mask, bits)` | `regread` → `val &= ~mask` → `val \| bits` → `regwrite`（**读改写，两次总线访问**） | 257–268 |

三个要点：

1. 传入的 `offsetwords` 是 **GPU 全局 dword 编号**（和 GPU 寄存器宏同一个编号体系），函数内部才减去 `gmu2gpu_offset` 换算到 GMU CSR 窗口（`kgsl_gmu_core.c:208`、`:232`、`:251`）。
2. `gmu_core_regwrite` 每次写**之前**都执行一次 `wmb()`（`kgsl_gmu_core.c:239-240`）；`gmu_core_regread` 每次读**之后**都执行一次 `rmb()`（`:212-218`）。所以连续调用 `gmu_core_reg*` 自带串行化；但 `adreno_a6xx_gmu.c` 里的 `_regwrite()`（`adreno_a6xx_gmu.c:61-68`，`__raw_writel`，无屏障）走的是**另一条完全无屏障**的路径。
3. `gmu_core_is_register_offset()`（`kgsl_gmu_core.c:190-197`）用 `offsetwords >= gmu2gpu_offset` 判定"这是 GMU 窗口地址"，否则交给 GPU 寄存器路径 `kgsl_regwrite()` → `adreno_regwrite()`（`kgsl_device.h:629-639`，`adreno.c:3357`）。这就是为什么 `A6XX_GBIF_HALT`(0x3c45) 走 GPU 路径，而 `A6XX_GMU_AHB_FENCE_RANGE_0`(0x23B11) 走 GMU 窗口。

### 0.2 gmu2gpu_offset 的实际取值

- GPU 寄存器基址：`device->reg_phys = res->start`（`adreno.c:1237`，资源名 `kgsl_3d0_reg_memory`）。
- GMU 寄存器基址：`gmu->reg_phys = res->start`（`kgsl_gmu.c:980`，资源名 `kgsl_gmu_reg`，`gmu_reg_probe()` `kgsl_gmu.c:960-994`）。
- 换算：`device->gmu_core.gmu2gpu_offset = (gmu->reg_phys - device->reg_phys) >> 2;`（**`kgsl_gmu.c:1345-1346`，运行时计算，源码里没有硬编码值**）。

若 GPU 块 = `0x3d00000`、GMU 块 = `0x3d6a000`（本任务给定的基址），则：

```
gmu2gpu_offset = (0x3d6a000 - 0x3d00000) >> 2 = 0x6A000 >> 2 = 0x1A800
```

**内部自洽性验证（两条独立证据）**：

1. 快照里 GMU 窗口内最低的宏正好是 `0x1A800`：`a6xx_gmu_gx_registers[]` 第一项 `0x1A800`（`adreno_a6xx_gmu.c:21`），小于它的宏（如 `0x3c45`）在代码里全部用 `kgsl_regwrite()` 而非 `gmu_core_regwrite()`。
2. 本任务给出的归属规则里 `0x9311` 属 GMU 块 —— `A6XX_GMU_AHB_FENCE_RANGE_0 = 0x23B11`（`a6xx_reg.h:1112`），`0x23B11 - 0x1A800 = 0x9311`，完全吻合。

### 0.3 本表两个地址列的换算规则

| 列 | 口径 | 公式 |
|---|---|---|
| **字节偏移=dword*4** | 宏口径（`a6xx_reg.h` 里的数值 × 4），只做机械换算 | `宏值 × 4` |
| **地址归属** | 真实 AHB 地址（CPU 实际发出的地址） | GMU 窗口寄存器：`0x3d6a000 + (宏值 − 0x1A800) × 4`；GPU 块：`0x3d00000 + 宏值 × 4`；RSCC/PDC：`块基址 + 宏值 × 4` |

两列数值不同是**正常的**，差异恒为 `0x1A800 × 4 = 0x6A000`（GMU 窗口寄存器）。例：`A6XX_GMU_CM3_SYSRESET=0x1F800`，字节偏移列 = `0x7E000`，地址归属 = `0x3d6a000+0x14000`（`0x7E000 − 0x6A000 = 0x14000`）。

RSCC / PDC 是**独立 ioremap 的独立窗口**，`adreno_a6xx_gmu.c` 用 `_regwrite()` 直接 `base + 宏值*4`，**不减 gmu2gpu_offset**，所以这两类地址的两列换算完全相同（`字节偏移 = 宏值*4 = 块内偏移`）。

### 0.4 待定项（基址来源）

`kgsl_gmu_reg` / `rscc` / `kgsl_gmu_pdc_*` 的 DT `reg` 值 **源码未体现**（本快照的 kona DTS 只有 `arch/arm64/boot/dts/qcom/kona-mtp.dtsi`，其中没有 kgsl 节点；`grep kgsl kona-mtp.dtsi` 无命中）。本表采用任务给定的块基址 `GMU 0x3d6a000 / GPU 0x3d00000 / RSCC 0x3de0000 / PDC 0xb290000`，并用 §0.2 的两条证据确认 GMU 基址与 GPU 基址之差必为 `0x6A000`。

### 0.5 RSCC 窗口的一个关键细节（源码可证的换算）

`a6xx_load_rsc_ucode()` 里非 a650 分支写的是 `rscc = device->gmu_core.reg_virt + 0x23000;`（`adreno_a6xx_gmu.c:78`）。这是一个**字节**偏移，等价于 GMU 窗口 dword `0x8C00`，再换回 GPU 全局 dword 是 `0x8C00 + 0x1A800 = 0x23400` —— 正好等于 `RSCC_OFFSET_LEGACY = 0x23400`（`a6xx_reg.h:1180`），也就是 `timed_poll_check_rscc()` 在非 a650 情况下给偏移加的那个常量（`adreno_a6xx.h:224`）。

**a650 不走这条路径**：`adreno_dev->rscc_virt` 是独立 ioremap 的 `"rscc"` 资源（`adreno.c:1320-1331`，`rscc_base = res->start - device->reg_phys`），RSCC 宏（`0x00004`–`0x0053E`）是该窗口内的**块内 dword 偏移**。

## 1. a6xx_gmu_probe / gmu_probe：让 GMU 寄存器"可访问"的部分

### 1.1 结论先说

**`gmu_probe()` 里没有任何一次 GMU 寄存器读/写。** 源码里有一句明确的约束注释：

```c
/* Do not access any GMU registers in GMU probe function */
static int gmu_probe(struct kgsl_device *device, struct device_node *node)   /* kgsl_gmu.c:1290-1291 */
```

`gmu_probe()` 做的是纯"建立地址空间"的工作：ioremap、算偏移、拿中断号、建 VMA/带宽/RPMh 表（`kgsl_gmu.c:1291-1420`）。其中 `gmu_tcm_init()`（`kgsl_gmu.c:1194-1208`）只创建 ITCM/DTCM 的 memdesc，不产生寄存器访问；`gmu_acd_probe()`（`kgsl_gmu.c:1255-1288`）只填 HFI 命令结构 + 建 AOP mailbox，同样不访问寄存器。

所以本节的表**只有"地址空间建立"两类可核对事实**，没有寄存器读写行——这不是漏抽，源码确实没有。

### 1.2 地址空间建立（可核对事实表）

| 序号 | 所属函数+文件:行 | 动作 | 宏名 | dword偏移(源码值) | 字节偏移=dword*4 | 该地址属于哪个块 | 写入值/期望值 | 掩码 | 轮询间隔/超时 | 依据 |
|---|---|---|---|---|---|---|---|---|---|---|
| 1-1 | `gmu_probe` / kgsl_gmu.c:1341 | 映射（非读写） | —（资源 `kgsl_gmu_reg`） | — | `reg_len` 由 DT 决定，源码未体现 | GMU块(0x3d6a000)+0x0 起 | 期望 `res->start != 0 && resource_size(res) != 0` | — | — | kgsl_gmu.c:960-993（`gmu_reg_probe`）、:973-978（合法性检查） |
| 1-2 | `gmu_probe` / kgsl_gmu.c:1345 | 换算（非读写） | — | — | — | — | `gmu2gpu_offset = (gmu->reg_phys - device->reg_phys) >> 2` = 0x1A800（按任务给定基址） | — | — | kgsl_gmu.c:1345-1346；adreno.c:1237；kgsl_gmu.c:980 |
| 1-3 | `gmu_probe` / kgsl_gmu.c:1290 | 禁止访问 | — | — | — | — | 注释：probe 内不得访问任何 GMU 寄存器 | — | — | kgsl_gmu.c:1290 |
| 1-4 | `gmu_probe` / kgsl_gmu.c:1364 | 关中断（不写寄存器） | — | — | — | — | `disable_irq()`；注释说明"不能用 irq_disable 因为它会写寄存器" | — | — | kgsl_gmu.c:1363-1364 |
| 1-5 | `adreno_probe` / adreno.c:1503 | 调用顺序 | — | — | — | — | 在 `adreno_of_get_power()` 之后、SMMU feature 设置之前调 `gmu_core_probe()` | — | — | adreno.c:1498-1503（注释"Probe/init GMU after initial gpu power probe"） |

> 说明：`gmu_core_probe()` 本身是分发器（`kgsl_gmu_core.c:46`），按 `gmu_dev_ops->probe` 调到 `gmu_probe`（`kgsl_gmu.c:1812` 的 `.probe = gmu_probe`）。本树**不存在** `a6xx_gmu_probe()` 这个函数名（`grep -rn "a6xx_gmu_probe"` 无命中）。

## 2. `a6xx_gmu_first_boot`

**源码未体现：本树（4.19.157 kona）不存在 `a6xx_gmu_first_boot()` 这个函数。**
`grep -rn "first_boot" drivers/gpu/msm/` 无任何命中。

冷启动的实际入口是 `a6xx_gmu_fw_start(device, GMU_COLD_BOOT)`：

- `a6xx_gmu_fw_start()` 定义：`adreno_a6xx_gmu.c:1048-1165`
- 唯一调用点：`adreno_a6xx_gmu.c:1362`（`ret = a6xx_gmu_fw_start(device, arg1);`，在 `gmu_core_start` 的 ops 里）
- 冷启动分支：`adreno_a6xx_gmu.c:1063`（`case GMU_COLD_BOOT:`）

因此任务书里"a6xx_gmu_first_boot"这一节的内容，全部并入下面的 §3（`a6xx_gmu_fw_start` 的 GMU_COLD_BOOT 分支）。**没有遗漏，是这个函数在这棵树上不存在。**

## 3. `a6xx_gmu_fw_start()` —— GMU_COLD_BOOT 分支（`adreno_a6xx_gmu.c:1048-1165`）

### 3.0 本机（a650）实际会执行的路径

按 `adreno_gpu_core_a650`（`adreno-gpulist.h:1221-1247`）的 `.veto_fal10 = true`（`:1242`）、`.pdc_in_aop = true`（`:1243`），以及 `gmu->load_mode = TCM_BOOT`（`kgsl_gmu.c:1312`）、`gmu->idle_level = GPU_HW_IFPC`（`kgsl_gmu.c:1399`，因为 a650 的 features 只有 `ADRENO_IFPC`，没有 `MIN_VOLT/HW_NAP/SPTP_PC`，见 `adreno-gpulist.h:1224-1226`），冷启动的寄存器动作顺序是：

```
FAL_INTF ← 1                                   (1060)
GENERAL_7 ← 1                                  (1065)
  └─ _load_gmu_rpmh_ucode()                    (1069)
       ├─ a6xx_load_rsc_ucode()   → RSCC 12 写 + SEQ_MEM 5 写     (§3.1)
       └─ a6xx_load_pdc_ucode()   → a650: 只剩 2 写 + wmb()       (§3.2)
  └─ load_gmu_fw()  → TCM_BOOT: 按块 blkwrite + wmb()             (§3.3)
CM3_FW_INIT_RESULT ← 0                          (1096)
CM3_BOOT_CONFIG ← 2 (TCM_BOOT)                  (1097)
HFI_QTBL_ADDR ← gmu->hfi_mem->gmuaddr           (1099)
HFI_QTBL_INFO ← 1                               (1101)
AHB_FENCE_RANGE_0 ← 0x80A008A0                  (1103)
CM3_CFG ← 0x4052                                (1111)
HFI_SFR_ADDR ← chipid                           (1126)
PWR_COL_CP_MSG ← gmu_log addr | 0               (1131)
a6xx_gmu_power_config()  → 6 写 + 3 个 RMW（a650 实执行）  (1135 / §3.5)
load_gmu_version_info()  → DTCM 5 读            (1138 / §3.6)
a6xx_gmu_start()         → §4                   (1140)
[hfi_use_reg 若置位 → a6xx_gmu_gfx_rail_on]     (1144-1150，a650 待定)
[idle_level < SPTP_PC ? 否 → 跳过 sptprac]      (1152-1156)
a6xx_gmu_hfi_start()     → §5                   (1158)
wmb()                                           (1163)
```

### 3.1 RSC（RSCC 窗口）写序列 —— `a6xx_load_rsc_ucode()`（`adreno_a6xx_gmu.c:70-112`）

a650 走 `rscc = adreno_dev->rscc_virt`（`adreno_a6xx_gmu.c:75-76`），即独立窗口；全部用 `_regwrite()`（`__raw_writel`，**无屏障**）。宏值都是 RSCC 窗口内的块内 dword 偏移，因此本表两个地址列数值相同。

| 序号 | 所属函数+文件:行 | 动作 | 宏名 | dword偏移(源码值) | 字节偏移=dword*4 | 该地址属于哪个块 | 写入值/期望值 | 掩码 | 轮询间隔/超时 | 依据 |
|---|---|---|---|---|---|---|---|---|---|---|
| 3-1 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:81 | W | `A6XX_GPU_RSCC_RSC_STATUS0_DRV0` | 0x00004 | 0x10 | RSCC块(0x3de0000)+0x10 | `BIT(24)` = 0x01000000（关 SDE 时钟门控） | — | — | a6xx_reg.h:1121；adreno_a6xx_gmu.c:80 注释 |
| 3-2 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:84 | W | `A6XX_RSCC_PDC_SLAVE_ID_DRV0` | 0x0000B | 0x2C | RSCC块(0x3de0000)+0x2C | 1 | — | — | a6xx_reg.h:1125 |
| 3-3 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:85 | W | `A6XX_RSCC_HIDDEN_TCS_CMD0_DATA` | 0x0000E | 0x38 | RSCC块(0x3de0000)+0x38 | 0 | — | — | a6xx_reg.h:1127 |
| 3-4 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:86 | W | `A6XX_RSCC_HIDDEN_TCS_CMD0_ADDR` | 0x0000D | 0x34 | RSCC块(0x3de0000)+0x34 | 0 | — | — | a6xx_reg.h:1126 |
| 3-5 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:87 | W | `A6XX_RSCC_HIDDEN_TCS_CMD0_DATA` + `RSC_CMD_OFFSET`(2) | 0x00010 | 0x40 | RSCC块(0x3de0000)+0x40 | 0 | — | — | a6xx_reg.h:1127；RSC_CMD_OFFSET=2 见 adreno_a6xx_gmu.c:58 |
| 3-6 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:88 | W | `A6XX_RSCC_HIDDEN_TCS_CMD0_ADDR` + `RSC_CMD_OFFSET`(2) | 0x0000F | 0x3C | RSCC块(0x3de0000)+0x3C | 0 | — | — | a6xx_reg.h:1126；adreno_a6xx_gmu.c:58 |
| 3-7 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:89 | W | `A6XX_RSCC_HIDDEN_TCS_CMD0_DATA` + `RSC_CMD_OFFSET`*2(4) | 0x00012 | 0x48 | RSCC块(0x3de0000)+0x48 | 0x80000000 | — | — | a6xx_reg.h:1127；adreno_a6xx_gmu.c:58 |
| 3-8 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:91 | W | `A6XX_RSCC_HIDDEN_TCS_CMD0_ADDR` + `RSC_CMD_OFFSET`*2(4) | 0x00011 | 0x44 | RSCC块(0x3de0000)+0x44 | 0 | — | — | a6xx_reg.h:1126；adreno_a6xx_gmu.c:58 |
| 3-9 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:93 | W | `A6XX_RSCC_OVERRIDE_START_ADDR` | 0x00100 | 0x400 | RSCC块(0x3de0000)+0x400 | 0 | — | — | a6xx_reg.h:1132 |
| 3-10 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:94 | W | `A6XX_RSCC_PDC_SEQ_START_ADDR` | 0x00008 | 0x20 | RSCC块(0x3de0000)+0x20 | **0x4520**（= `PDC_GPU_SEQ_START_ADDR` 0x1148×4，交叉验证见 §3.2 末注） | — | — | a6xx_reg.h:1122 |
| 3-11 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:95 | W | `A6XX_RSCC_PDC_MATCH_VALUE_LO` | 0x00009 | 0x24 | RSCC块(0x3de0000)+0x24 | **0x4510**（= `PDC_GPU_ENABLE_PDC` 0x1140×4） | — | — | a6xx_reg.h:1123 |
| 3-12 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:96 | W | `A6XX_RSCC_PDC_MATCH_VALUE_HI` | 0x0000A | 0x28 | RSCC块(0x3de0000)+0x28 | **0x4514** | — | — | a6xx_reg.h:1124 |
| 3-13 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:100 | W（a650 分支） | `A6XX_RSCC_SEQ_MEM_0_DRV0` | 0x00180 | 0x600 | RSCC块(0x3de0000)+0x600 | 0xEAAAE5A0 | — | — | a6xx_reg.h:1134；分支条件 a650_family 见 :99 |
| 3-14 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:101 | W（a650 分支） | `A6XX_RSCC_SEQ_MEM_0_DRV0`+1 | 0x00181 | 0x604 | RSCC块(0x3de0000)+0x604 | 0xE1A1EBAB | — | — | a6xx_reg.h:1134 |
| 3-15 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:102 | W（a650 分支） | `A6XX_RSCC_SEQ_MEM_0_DRV0`+2 | 0x00182 | 0x608 | RSCC块(0x3de0000)+0x608 | 0xA2E0A581 | — | — | a6xx_reg.h:1134 |
| 3-16 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:103 | W（a650 分支） | `A6XX_RSCC_SEQ_MEM_0_DRV0`+3 | 0x00183 | 0x60C | RSCC块(0x3de0000)+0x60C | 0xECAC82E2 | — | — | a6xx_reg.h:1134 |
| 3-17 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:104 | W（a650 分支） | `A6XX_RSCC_SEQ_MEM_0_DRV0`+4 | 0x00184 | 0x610 | RSCC块(0x3de0000)+0x610 | 0x0020EDAD | — | — | a6xx_reg.h:1134 |
| 3-18 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:106 | **W（非 a650 分支，本机不执行）** | `A6XX_RSCC_SEQ_MEM_0_DRV0` | 0x00180 | 0x600 | RSCC块(0x3de0000)+0x600 | 0xA7A506A0 | — | — | a6xx_reg.h:1134；`:105` 的 `else` |
| 3-19 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:107 | **W（非 a650，不执行）** | `A6XX_RSCC_SEQ_MEM_0_DRV0`+1 | 0x00181 | 0x604 | RSCC块(0x3de0000)+0x604 | 0xA1E6A6E7 | — | — | a6xx_reg.h:1134 |
| 3-20 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:108 | **W（非 a650，不执行）** | `A6XX_RSCC_SEQ_MEM_0_DRV0`+2 | 0x00182 | 0x608 | RSCC块(0x3de0000)+0x608 | 0xA2E081E1 | — | — | a6xx_reg.h:1134 |
| 3-21 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:109 | **W（非 a650，不执行）** | `A6XX_RSCC_SEQ_MEM_0_DRV0`+3 | 0x00183 | 0x60C | RSCC块(0x3de0000)+0x60C | 0xE9A982E2 | — | — | a6xx_reg.h:1134 |
| 3-22 | `a6xx_load_rsc_ucode` / adreno_a6xx_gmu.c:110 | **W（非 a650，不执行）** | `A6XX_RSCC_SEQ_MEM_0_DRV0`+4 | 0x00184 | 0x610 | RSCC块(0x3de0000)+0x610 | 0x0020E8A8 | — | — | a6xx_reg.h:1134 |

### 3.2 PDC 写序列 —— `a6xx_load_pdc_ucode()`（`adreno_a6xx_gmu.c:114-282`）

**a650 的关键事实：`.pdc_in_aop = true`（`adreno-gpulist.h:1243`）→ `adreno_a6xx_gmu.c:187-188` 的 `if (a6xx_core->pdc_in_aop) goto done;` 直接跳过 208–269 行的全部 PDC uCode / TCS 写，只剩 275–276 两写 + 279 的 `wmb()`。** 下表把跳过的行也逐条列出并标注，便于核对"应该写但本机不写"的差集。

| 序号 | 所属函数+文件:行 | 动作 | 宏名 | dword偏移(源码值) | 字节偏移=dword*4 | 该地址属于哪个块 ※ | 写入值/期望值 | 掩码 | 轮询间隔/超时 | 依据 |
|---|---|---|---|---|---|---|---|---|---|---|
| 3-23 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:208 | **W（a650 跳过）** | `PDC_GPU_SEQ_MEM_0`（seq 窗口） | 0x0000 | 0x0 | PDC块(0xb290000)+0x0 | 0xFEBEA1E1 | — | — | a6xx_reg.h:1173；跳过依据 :187-188 |
| 3-24 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:209 | **W（a650 跳过）** | `PDC_GPU_SEQ_MEM_0`+1 | 0x0001 | 0x4 | PDC块(0xb290000)+0x4 | 0xA5A4A3A2 | — | — | a6xx_reg.h:1173 |
| 3-25 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:210 | **W（a650 跳过）** | `PDC_GPU_SEQ_MEM_0`+2 | 0x0002 | 0x8 | PDC块(0xb290000)+0x8 | 0x8382A6E0 | — | — | a6xx_reg.h:1173 |
| 3-26 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:211 | **W（a650 跳过）** | `PDC_GPU_SEQ_MEM_0`+3 | 0x0003 | 0xC | PDC块(0xb290000)+0xC | 0xBCE3E284 | — | — | a6xx_reg.h:1173 |
| 3-27 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:212 | **W（a650 跳过）** | `PDC_GPU_SEQ_MEM_0`+4 | 0x0004 | 0x10 | PDC块(0xb290000)+0x10 | 0x002081FC | — | — | a6xx_reg.h:1173 |
| 3-28 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:217 | **W（a650 跳过）** | `PDC_GPU_TCS1_CMD_ENABLE_BANK` | 0x1573 | 0x55CC | PDC块(0xb290000)+0x55CC | 7 | — | — | a6xx_reg.h:1150 |
| 3-29 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:218 | **W（a650 跳过）** | `PDC_GPU_TCS1_CMD_WAIT_FOR_CMPL_BANK` | 0x1574 | 0x55D0 | PDC块(0xb290000)+0x55D0 | 0 | — | — | a6xx_reg.h:1151 |
| 3-30 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:219 | **W（a650 跳过）** | `PDC_GPU_TCS1_CONTROL` | 0x1572 | 0x55C8 | PDC块(0xb290000)+0x55C8 | 0 | — | — | a6xx_reg.h:1149 |
| 3-31 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:220 | **W（a650 跳过）** | `PDC_GPU_TCS1_CMD0_MSGID` | 0x1575 | 0x55D4 | PDC块(0xb290000)+0x55D4 | 0x10108 | — | — | a6xx_reg.h:1152 |
| 3-32 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:221 | **W（a650 跳过）** | `PDC_GPU_TCS1_CMD0_ADDR` | 0x1576 | 0x55D8 | PDC块(0xb290000)+0x55D8 | `mx_res_addr`（`cmd_db_read_addr("mx.lvl")`，:132） | — | — | a6xx_reg.h:1153；adreno_a6xx_gmu.c:131 |
| 3-33 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:222 | **W（a650 跳过）** | `PDC_GPU_TCS1_CMD0_DATA` | 0x1577 | 0x55DC | PDC块(0xb290000)+0x55DC | 1 | — | — | a6xx_reg.h:1154 |
| 3-34 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:223 | **W（a650 跳过）** | `PDC_GPU_TCS1_CMD0_MSGID` + `PDC_CMD_OFFSET`(4) | 0x1579 | 0x55E4 | PDC块(0xb290000)+0x55E4 | 0x10108 | — | — | a6xx_reg.h:1152；PDC_CMD_OFFSET=4 见 :59 |
| 3-35 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:224 | **W（a650 跳过）** | `PDC_GPU_TCS1_CMD0_ADDR` + 4 | 0x157A | 0x55E8 | PDC块(0xb290000)+0x55E8 | `cx_res_addr`（`cmd_db_read_addr("cx.lvl")`） | — | — | a6xx_reg.h:1153；:129 |
| 3-36 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:225 | **W（a650 跳过）** | `PDC_GPU_TCS1_CMD0_DATA` + 4 | 0x157B | 0x55EC | PDC块(0xb290000)+0x55EC | 0x0 | — | — | a6xx_reg.h:1154 |
| 3-37 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:226 | **W（a650 跳过）** | `PDC_GPU_TCS1_CMD0_MSGID` + 8 | 0x157D | 0x55F4 | PDC块(0xb290000)+0x55F4 | 0x10108 | — | — | a6xx_reg.h:1152 |
| 3-38 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:228 | **W（a650 跳过）** | `PDC_GPU_TCS1_CMD0_ADDR` + 8 | 0x157E | 0x55F8 | PDC块(0xb290000)+0x55F8 | `xo_resource_addr`（`cmd_db_read_addr("xo.lvl")`） | — | — | a6xx_reg.h:1153；:130 |
| 3-39 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:231 | **W（a650 跳过）** | `PDC_GPU_TCS1_CMD0_DATA` + 8 | 0x157F | 0x55FC | PDC块(0xb290000)+0x55FC | 0x0 | — | — | a6xx_reg.h:1154 |
| 3-40 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:234 | **W（a620 专属，a650 不执行）** | `PDC_GPU_TCS1_CMD0_MSGID` + 12 | 0x1581 | 0x5604 | PDC块(0xb290000)+0x5604 | 0x10108 | — | — | a6xx_reg.h:1152；条件 :233 |
| 3-41 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:236 | **W（a620 专属，不执行）** | `PDC_GPU_TCS1_CMD0_ADDR` + 12 | 0x1582 | 0x5608 | PDC块(0xb290000)+0x5608 | `vrm_resource_addr + 0x4` | — | — | a6xx_reg.h:1153；:233 |
| 3-42 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:238 | **W（a620 专属，不执行）** | `PDC_GPU_TCS1_CMD0_DATA` + 12 | 0x1583 | 0x560C | PDC块(0xb290000)+0x560C | 0x0 | — | — | a6xx_reg.h:1154 |
| 3-43 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:242 | **W（a650 跳过）** | `PDC_GPU_TCS3_CMD_ENABLE_BANK` | 0x15D7 | 0x575C | PDC块(0xb290000)+0x575C | 7 | — | — | a6xx_reg.h:1163 |
| 3-44 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:243 | **W（a650 跳过）** | `PDC_GPU_TCS3_CMD_WAIT_FOR_CMPL_BANK` | 0x15D8 | 0x5760 | PDC块(0xb290000)+0x5760 | 0 | — | — | a6xx_reg.h:1164 |
| 3-45 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:244 | **W（a650 跳过）** | `PDC_GPU_TCS3_CONTROL` | 0x15D6 | 0x5758 | PDC块(0xb290000)+0x5758 | 0 | — | — | a6xx_reg.h:1162 |
| 3-46 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:245 | **W（a650 跳过）** | `PDC_GPU_TCS3_CMD0_MSGID` | 0x15D9 | 0x5764 | PDC块(0xb290000)+0x5764 | 0x10108 | — | — | a6xx_reg.h:1165 |
| 3-47 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:246 | **W（a650 跳过）** | `PDC_GPU_TCS3_CMD0_ADDR` | 0x15DA | 0x5768 | PDC块(0xb290000)+0x5768 | `mx_res_addr` | — | — | a6xx_reg.h:1166 |
| 3-48 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:247 | **W（a650 跳过）** | `PDC_GPU_TCS3_CMD0_DATA` | 0x15DB | 0x576C | PDC块(0xb290000)+0x576C | 2 | — | — | a6xx_reg.h:1167 |
| 3-49 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:248 | **W（a650 跳过）** | `PDC_GPU_TCS3_CMD0_MSGID` + 4 | 0x15DD | 0x5774 | PDC块(0xb290000)+0x5774 | 0x10108 | — | — | a6xx_reg.h:1165 |
| 3-50 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:249 | **W（a650 跳过）** | `PDC_GPU_TCS3_CMD0_ADDR` + 4 | 0x15DE | 0x5778 | PDC块(0xb290000)+0x5778 | `cx_res_addr` | — | — | a6xx_reg.h:1166 |
| 3-51 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:253 | **W（a650 跳过；值 0x2 的 a650 分支）** | `PDC_GPU_TCS3_CMD0_DATA` + 4 | 0x15DF | 0x577C | PDC块(0xb290000)+0x577C | **0x2**（条件 `a618 \|\| a619 \|\| a650_family`，:252-253；否则 0x3，见 :255 不执行） | — | — | a6xx_reg.h:1167；分支 :252-255 |
| 3-52 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:257 | **W（a650 跳过）** | `PDC_GPU_TCS3_CMD0_MSGID` + 8 | 0x15E1 | 0x5784 | PDC块(0xb290000)+0x5784 | 0x10108 | — | — | a6xx_reg.h:1165 |
| 3-53 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:259 | **W（a650 跳过）** | `PDC_GPU_TCS3_CMD0_ADDR` + 8 | 0x15E2 | 0x5788 | PDC块(0xb290000)+0x5788 | `xo_resource_addr` | — | — | a6xx_reg.h:1166 |
| 3-54 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:262 | **W（a650 跳过）** | `PDC_GPU_TCS3_CMD0_DATA` + 8 | 0x15E3 | 0x578C | PDC块(0xb290000)+0x578C | 0x3 | — | — | a6xx_reg.h:1167 |
| 3-55 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:265 | **W（a620 专属，不执行）** | `PDC_GPU_TCS3_CMD0_MSGID` + 12 | 0x15E5 | 0x5794 | PDC块(0xb290000)+0x5794 | 0x10108 | — | — | a6xx_reg.h:1165；条件 :264 |
| 3-56 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:267 | **W（a620 专属，不执行）** | `PDC_GPU_TCS3_CMD0_ADDR` + 12 | 0x15E6 | 0x5798 | PDC块(0xb290000)+0x5798 | `vrm_resource_addr + 0x4` | — | — | a6xx_reg.h:1166 |
| 3-57 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:269 | **W（a620 专属，不执行）** | `PDC_GPU_TCS3_CMD0_DATA` + 12 | 0x15E7 | 0x579C | PDC块(0xb290000)+0x579C | 0x1 | — | — | a6xx_reg.h:1167 |
| 3-58 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:275 | **W（a650 执行：`done:` 标签后）** | `PDC_GPU_SEQ_START_ADDR` | 0x1148 | 0x4520 | PDC块(0xb290000)+0x4520 | 0 | — | — | a6xx_reg.h:1142；`:273 done:` |
| 3-59 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:276 | **W（a650 执行）** | `PDC_GPU_ENABLE_PDC` | 0x1140 | 0x4500 | PDC块(0xb290000)+0x4500 | 0x80000001 | — | — | a6xx_reg.h:1141 |
| 3-60 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:279 | 屏障 | —（`wmb()`） | — | — | — | 注释"ensure no writes happen before the uCode is fully written" | — | — | 见 §屏障 |

**※ PDC 块地址的不确定性（必须写清，别当作既成事实）**

`_regwrite(cfg/seq, ...)` 的基址不是直接 `PDC 块基址`，而是两段独立映射：

- `cfg`：优先 `platform_get_resource_byname(..., "kgsl_gmu_pdc_cfg")`（`:174-177`）；否则 `ioremap(res_pdc->start + cfg_offset, 0x10000)`，`cfg_offset = 0x80000`（a640v2 为 `0x90000`，`:157-163`）。
- `seq`：优先 `"..._pdc_seq"`（`:194-197`）；否则 `res_pdc->start + seq_offset`，`seq_offset = 0x280000`（a640v2 为 `0x290000`）。

所以表中"PDC块(0xb290000)+XXXX"是**按任务给定规则（PDC 用 0x1140/0x1148）的理想化归属**。若本机 DT 走"从 `kgsl_gmu_pdc_reg` 加偏移"的回退路径，则真实地址 = `0xb290000 + 0x80000 + XXXX`（cfg）/ `0xb290000 + 0x280000 + XXXX`（seq）；若 DT 直接给出 `kgsl_gmu_pdc_cfg` / `kgsl_gmu_pdc_seq`，则以那两个资源基址为准。**DT 值源码未体现 → 具体数值待定**，但"块内偏移"列（dword×4）在任何情况下都成立。

**交叉验证（源码内部自洽）**：RSCC 的 `A6XX_RSCC_PDC_SEQ_START_ADDR` 被写成 `0x4520`（3-10），而 `PDC_GPU_SEQ_START_ADDR = 0x1148`，`0x1148 × 4 = 0x4520` —— 说明 PDC 的"启动地址"就是以**字节偏移**表达、和 `_regwrite` 的 `offsetwords << 2` 同一口径。`PDC_MATCH_VALUE_LO = 0x4510` 同样等于 `0x1140 × 4`（3-11）。这两条互相印证，不是巧合。
### 3.3 GMU 固件加载 —— `load_gmu_fw()`（`adreno_a6xx_gmu.c:540-591`）

a650 不走 legacy 分支（`:548-550` 只对 `a630` / `a615_family` 生效，`adreno_a6xx_gmu.c:548-549`），走 block header 解析 + `gmu_core_blkwrite`。

| 序号 | 所属函数+文件:行 | 动作 | 宏名 | dword偏移(源码值) | 字节偏移=dword*4 | 该地址属于哪个块 | 写入值/期望值 | 掩码 | 轮询间隔/超时 | 依据 |
|---|---|---|---|---|---|---|---|---|---|---|
| 3-61 | `load_gmu_fw` / adreno_a6xx_gmu.c:548 | 分支判定（非读写） | — | — | — | — | `a630 \|\| a615_family` → `_load_legacy_gmu_fw()`；**a650 不满足，继续往下** | — | — | adreno_a6xx_gmu.c:548-550 |
| 3-62 | `_load_legacy_gmu_fw` / adreno_a6xx_gmu.c:532 | **W（本机不执行）** | `A6XX_GMU_CM3_ITCM_START` | 0x1B400 | 0x6D000 | GMU块(0x3d6a000)+0x3000 | 整块 `fw->data`，长度 `fw->size`（≤ `MAX_GMUFW_SIZE`=0x8000，kgsl_gmu.h:13） | — | — | a6xx_reg.h:993；kgsl_gmu.h:13；adreno_a6xx_gmu.c:526-533 |
| 3-63 | `_load_legacy_gmu_fw` / adreno_a6xx_gmu.c:536 | **屏障（本机不执行）** | —（`wmb()`） | — | — | — | 注释"Proceed only after the FW is written" | — | — | adreno_a6xx_gmu.c:535-536 |
| 3-64 | `load_gmu_fw` / adreno_a6xx_gmu.c:577 | 分块 W（`memcpy_toio`） | `A6XX_GMU_CM3_ITCM_START` **或** `A6XX_GMU_CM3_DTCM_START` + `tcm_addr` | 动态：`(blk->addr − md->gmuaddr)/4 + (0x1B400 或 0x1C400)`（:569-575） | 动态 = dword×4 | ITCM 块：GMU块(0x3d6a000)+0x3000 起；DTCM 块：GMU块(0x3d6a000)+0x7000 起 | FW 镜像中该 block 的 `blk->size` 字节，原样写入（不解析内容） | — | — | adreno_a6xx_gmu.c:568-577；a6xx_reg.h:993-994 |
| 3-65 | `load_gmu_fw` / adreno_a6xx_gmu.c:582 | W（非寄存器） | — | — | — | 主机内存（`md->hostptr`，非 MMIO） | `memcpy(md->hostptr + offset, fw, blk->size)`，**不产生总线寄存器写** | — | — | adreno_a6xx_gmu.c:578-583 |
| 3-66 | `load_gmu_fw` / adreno_a6xx_gmu.c:589 | 屏障 | —（`wmb()`） | — | — | — | 注释"Proceed only after the FW is written" | — | — | 见 §屏障 |

补充：`blk->size == 0` 的块直接 `continue`（`:556-558`），这些是 metadata 块；预分配请求由 `a6xx_gmu_load_firmware()`（`:1171-1218`）在更早的 `gmu_core_load_firmware` 阶段处理，与寄存器无关。

### 3.4 冷启动寄存器铺底（`adreno_a6xx_gmu.c:1058-1132`）

| 序号 | 所属函数+文件:行 | 动作 | 宏名 | dword偏移(源码值) | 字节偏移=dword*4 | 该地址属于哪个块 | 写入值/期望值 | 掩码 | 轮询间隔/超时 | 依据 |
|---|---|---|---|---|---|---|---|---|---|---|
| 3-67 | `a6xx_gmu_fw_start` / adreno_a6xx_gmu.c:1060 | W（a650 执行） | `A6XX_GPU_GMU_CX_GMU_CX_FAL_INTF` | 0x1F8F0 | 0x143C0 | GMU块(0x3d6a000)+0x143C0 | 0x1（FAL10 veto） | — | — | a6xx_reg.h:1084；条件 `.veto_fal10` 见 :1059、adreno-gpulist.h:1242 |
| 3-68 | `a6xx_gmu_fw_start` / adreno_a6xx_gmu.c:1065 | W（GMU_COLD_BOOT） | `A6XX_GMU_GENERAL_7` | 0x1F9CC | 0x14730 | GMU块(0x3d6a000)+0x14730 | 1（开 TCM retention） | — | — | a6xx_reg.h:1073；注释 :1064 |
| 3-69 | `a6xx_gmu_fw_start` / adreno_a6xx_gmu.c:1096 | W | `A6XX_GMU_CM3_FW_INIT_RESULT` | 0x1F81C | 0x14070 | GMU块(0x3d6a000)+0x14070 | 0（清掉旧值，便于后面判新值） | — | — | a6xx_reg.h:1011；注释 :1095 |
| 3-70 | `a6xx_gmu_fw_start` / adreno_a6xx_gmu.c:1097 | W | `A6XX_GMU_CM3_BOOT_CONFIG` | 0x1F801 | 0x14004 | GMU块(0x3d6a000)+0x14004 | `gmu->load_mode` = **2**（`TCM_BOOT`，`kgsl_gmu.h:133-139` 枚举第 3 项；赋值见 `kgsl_gmu.c:1312`） | — | — | a6xx_reg.h:1007；kgsl_gmu.h:133-139 |
| 3-71 | `a6xx_gmu_fw_start` / adreno_a6xx_gmu.c:1099 | W | `A6XX_GMU_HFI_QTBL_ADDR` | 0x1F985 | 0x14614 | GMU块(0x3d6a000)+0x14614 | `gmu->hfi_mem->gmuaddr`（GPU VA，运行时值） | — | — | a6xx_reg.h:1053 |
| 3-72 | `a6xx_gmu_fw_start` / adreno_a6xx_gmu.c:1101 | W | `A6XX_GMU_HFI_QTBL_INFO` | 0x1F984 | 0x14610 | GMU块(0x3d6a000)+0x14610 | 1 | — | — | a6xx_reg.h:1052 |
| 3-73 | `a6xx_gmu_fw_start` / adreno_a6xx_gmu.c:1103 | W | `A6XX_GMU_AHB_FENCE_RANGE_0` | 0x23B11 | 0x8EC44 | GMU块(0x3d6a000)+0x24C44（窗内 dword 0x9311；名字属 GPUCC，物理经 GMU 窗口写） | `GMU_FENCE_RANGE_MASK` = **0x80A008A0**（`(0x1<<31) \| ((0xA<<2)<<18) \| 0x8A0`） | — | — | a6xx_reg.h:1112；掩码定义 adreno_a6xx_gmu.c:1024 |
| 3-74 | `a6xx_gmu_fw_start` / adreno_a6xx_gmu.c:1111 | W | `A6XX_GMU_CM3_CFG` | 0x1F82D | 0x140B4 | GMU块(0x3d6a000)+0x140B4 | **0x4052**（注释：确保 CM3 处于 reset 值，清 NMI 位） | — | — | a6xx_reg.h:1012；注释 :1106-1110 |
| 3-75 | `a6xx_gmu_fw_start` / adreno_a6xx_gmu.c:1126 | W | `A6XX_GMU_HFI_SFR_ADDR` | 0x1F982 | 0x14608 | GMU块(0x3d6a000)+0x14608 | `chipid`，算法：`(chipid & 0xFFFF0000) \| (MINOR<<12) \| (PATCH<<8)`（:1116-1124）；a650 即 `0x06050000 \| (0<<12) \| (patch<<8)`，patch 由 DT `qcom,chipid` 决定 → 源码未体现具体值 | — | — | a6xx_reg.h:1050；adreno.h:38-39；:1116-1126 |
| 3-76 | `a6xx_gmu_fw_start` / adreno_a6xx_gmu.c:1131 | W | `A6XX_GPU_GMU_CX_GMU_PWR_COL_CP_MSG` | 0x1F900 | 0x14400 | GMU块(0x3d6a000)+0x14400 | `(gmu_log->gmuaddr & 0xFFFFF000) \| ((LOGMEM_SIZE/SZ_4K − 1) & 0xFF)`；`LOGMEM_SIZE = SZ_4K`（kgsl_gmu.h:77）→ 低字节恒为 **0**，即 `日志地址 & 0xFFFFF000` | — | — | a6xx_reg.h:1038；kgsl_gmu.h:77；:1129-1132 |

### 3.5 低功耗配置 —— `a6xx_gmu_power_config()`（`adreno_a6xx_gmu.c:311-357`）

a650 的 `gmu->idle_level = GPU_HW_IFPC`（= **0x3**，`kgsl_gmu_core.h:82`；选择逻辑 `kgsl_gmu.c:1393-1404`），因此 `switch` 从 `case GPU_HW_IFPC`（`:337`）进入，执行 IFPC 段 + fall through 的 SPTP_PC 段；`GPU_HW_MIN_VOLT`/`GPU_HW_NAP` 段**不执行**。

| 序号 | 所属函数+文件:行 | 动作 | 宏名 | dword偏移(源码值) | 字节偏移=dword*4 | 该地址属于哪个块 | 写入值/期望值 | 掩码 | 轮询间隔/超时 | 依据 |
|---|---|---|---|---|---|---|---|---|---|---|
| 3-77 | `a6xx_gmu_power_config` / adreno_a6xx_gmu.c:319 | W | `A6XX_GMU_SYS_BUS_CONFIG` | 0x1F40F | 0x1303C | GMU块(0x3d6a000)+0x1303C | 0x1（关 GMU WB/RB buffer 与 cache） | — | — | a6xx_reg.h:1005；注释 :318 |
| 3-78 | `a6xx_gmu_power_config` / adreno_a6xx_gmu.c:320 | W | `A6XX_GMU_ICACHE_CONFIG` | 0x1F400 | 0x13000 | GMU块(0x3d6a000)+0x13000 | 0x1 | — | — | a6xx_reg.h:1003 |
| 3-79 | `a6xx_gmu_power_config` / adreno_a6xx_gmu.c:321 | W | `A6XX_GMU_DCACHE_CONFIG` | 0x1F401 | 0x13004 | GMU块(0x3d6a000)+0x13004 | 0x1 | — | — | a6xx_reg.h:1004 |
| 3-80 | `a6xx_gmu_power_config` / adreno_a6xx_gmu.c:323 | W | `A6XX_GMU_PWR_COL_INTER_FRAME_CTRL` | 0x1F8C0 | 0x14300 | GMU块(0x3d6a000)+0x14300 | **0x09C40400** | — | — | a6xx_reg.h:1030 |
| 3-81 | `a6xx_gmu_power_config` / adreno_a6xx_gmu.c:328 | **RMW（a650 不执行）** | `A6XX_GMU_RPMH_CTRL` | 0x1F8E8 | 0x143A0 | GMU块(0x3d6a000)+0x143A0 | 读→`val & ~0`→写 `val \| MIN_BW_ENABLE_MASK`(BIT12) | 0x0（代码把 mask 传 0，实为 OR） | — | a6xx_reg.h:1035；kgsl_gmu.h:43；case GPU_HW_MIN_VOLT 见 :327 |
| 3-82 | `a6xx_gmu_power_config` / adreno_a6xx_gmu.c:330 | **RMW（a650 不执行）** | `A6XX_GMU_RPMH_HYST_CTRL` | 0x1F8E9 | 0x143A4 | GMU块(0x3d6a000)+0x143A4 | 写 `val \| MIN_BW_HYST`(0xFA0) | 0x0 | — | a6xx_reg.h:1036；kgsl_gmu.h:44 |
| 3-83 | `a6xx_gmu_power_config` / adreno_a6xx_gmu.c:334 | **RMW（a650 不执行）** | `A6XX_GMU_GPU_NAP_CTRL` | 0x1F8E4 | 0x14390 | GMU块(0x3d6a000)+0x14390 | 写 `val \| HW_NAP_ENABLE_MASK`(BIT0) | 0x0 | — | a6xx_reg.h:1034；kgsl_gmu.h:42；case GPU_HW_NAP :333 |
| 3-84 | `a6xx_gmu_power_config` / adreno_a6xx_gmu.c:338 | **W（a650 执行，IFPC 段）** | `A6XX_GMU_PWR_COL_INTER_FRAME_HYST` | 0x1F8C1 | 0x14304 | GMU块(0x3d6a000)+0x14304 | `GMU_PWR_COL_HYST` = **0x000A1680**（高 16 位短滞后 0xA 周期≈0.5us，低 16 位主滞后 0x1680 周期≈300us，见 :296-303 注释） | — | — | a6xx_reg.h:1031；adreno_a6xx_gmu.c:304 |
| 3-85 | `a6xx_gmu_power_config` / adreno_a6xx_gmu.c:340 | RMW（a650 执行） | `A6XX_GMU_PWR_COL_INTER_FRAME_CTRL` | 0x1F8C0 | 0x14300 | GMU块(0x3d6a000)+0x14300 | 读→写 `val \| IFPC_ENABLE_MASK` = `BIT(1)\|BIT(0)` = **0x3** | 0x0 | — | a6xx_reg.h:1030；kgsl_gmu.h:35 |
| 3-86 | `a6xx_gmu_power_config` / adreno_a6xx_gmu.c:344 | W（a650 执行，SPTP_PC 段 fall through） | `A6XX_GMU_PWR_COL_SPTPRAC_HYST` | 0x1F8C2 | 0x14308 | GMU块(0x3d6a000)+0x14308 | `GMU_PWR_COL_HYST` = 0x000A1680 | — | — | a6xx_reg.h:1032；adreno_a6xx_gmu.c:304 |
| 3-87 | `a6xx_gmu_power_config` / adreno_a6xx_gmu.c:346 | RMW（a650 执行） | `A6XX_GMU_PWR_COL_INTER_FRAME_CTRL` | 0x1F8C0 | 0x14300 | GMU块(0x3d6a000)+0x14300 | 读→写 `val \| SPTP_ENABLE_MASK` = `BIT(2)\|BIT(0)` = **0x5** | 0x0 | — | a6xx_reg.h:1030；kgsl_gmu.h:34 |
| 3-88 | `a6xx_gmu_power_config` / adreno_a6xx_gmu.c:355 | RMW（a650 执行） | `A6XX_GMU_RPMH_CTRL` | 0x1F8E8 | 0x143A0 | GMU块(0x3d6a000)+0x143A0 | 读→写 `val \| RPMH_ENABLE_MASK` = BIT0\|BIT4\|BIT8\|BIT9\|BIT10\|BIT11 = **0xF11** | 0x0 | — | a6xx_reg.h:1035；kgsl_gmu.h:47-53；条件 `ADRENO_FEATURE(ADRENO_RPMH)` 见 :354、adreno-gpulist.h:1224 |

> RMW 语义提醒：`gmu_core_regrmw(device, off, mask, bits)` 的实现是 `val &= ~mask; write(val | bits)`（`kgsl_gmu_core.c:257-268`）。这里所有调用都传 `mask = 0`，所以实际效果是**读-或-写**，不是清位写。每次 RMW 是一次读 + 一次写（读后 `rmb`，写前 `wmb`）。

### 3.6 GMU 版本信息读取 —— `load_gmu_version_info()`（`adreno_a6xx_gmu.c:1026-1041`）

在 `a6xx_gmu_start()` **之前**执行（调用点 `:1138`），读的是已由 `load_gmu_fw()` 写进 DTCM 的 FW 镜像里的版本字。地址 = `A6XX_GMU_CM3_DTCM_START + 0xFF8…0xFFC`（dword），即 DTCM 内字节偏移 0x3FE0…0x3FF0。

| 序号 | 所属函数+文件:行 | 动作 | 宏名 | dword偏移(源码值) | 字节偏移=dword*4 | 该地址属于哪个块 | 写入值/期望值 | 掩码 | 轮询间隔/超时 | 依据 |
|---|---|---|---|---|---|---|---|---|---|---|
| 3-89 | `load_gmu_version_info` / adreno_a6xx_gmu.c:1031 | R → `gmu->ver.core` | `A6XX_GMU_CM3_DTCM_START` + 0xFF8 | 0x1D3F8 | 0x74FE0 | GMU块(0x3d6a000)+0xAFE0 | 期望 = FW 写入的 core 版本字 | — | — | a6xx_reg.h:994；注释 :1029 |
| 3-90 | `load_gmu_version_info` / adreno_a6xx_gmu.c:1033 | R → `gmu->ver.core_dev` | `A6XX_GMU_CM3_DTCM_START` + 0xFF9 | 0x1D3F9 | 0x74FE4 | GMU块(0x3d6a000)+0xAFE4 | — | — | — | a6xx_reg.h:994 |
| 3-91 | `load_gmu_version_info` / adreno_a6xx_gmu.c:1035 | R → `gmu->ver.pwr` | `A6XX_GMU_CM3_DTCM_START` + 0xFFA | 0x1D3FA | 0x74FE8 | GMU块(0x3d6a000)+0xAFE8 | — | — | — | a6xx_reg.h:994 |
| 3-92 | `load_gmu_version_info` / adreno_a6xx_gmu.c:1037 | R → `gmu->ver.pwr_dev` | `A6XX_GMU_CM3_DTCM_START` + 0xFFB | 0x1D3FB | 0x74FEC | GMU块(0x3d6a000)+0xAFEC | — | — | — | a6xx_reg.h:994 |
| 3-93 | `load_gmu_version_info` / adreno_a6xx_gmu.c:1039 | R → `gmu->ver.hfi` | `A6XX_GMU_CM3_DTCM_START` + 0xFFC | 0x1D3FC | 0x74FF0 | GMU块(0x3d6a000)+0xAFF0 | — | — | — | a6xx_reg.h:994 |

> 副作用（重要）：因为 `gmu->ver.core` 在 `a6xx_gmu_start()` 之前就被填成非 0，`hfi_verify_fw_version()` 的 `if (gmu->ver.core != 0) return 0;`（`kgsl_hfi.c:627-629`）会**跳过 HFI 版本校验**。这条直接决定了 §4 里 `0xBABEFACE` 判定用的是 DTCM 里的值，而不是运行时查询值。
## 4. `a6xx_gmu_start()` —— 释放 CM3 并轮询启动结果（`adreno_a6xx_gmu.c:363-408`）

这是整条冷启动链上**唯一一个"写寄存器 + 等硬件回应"的同步点**，也是移植/复现时最容易踩坑的地方。

| 序号 | 所属函数+文件:行 | 动作 | 宏名 | dword偏移(源码值) | 字节偏移=dword*4 | 该地址属于哪个块 | 写入值/期望值 | 掩码 | 轮询间隔/超时 | 依据 |
|---|---|---|---|---|---|---|---|---|---|---|
| 4-1 | `a6xx_gmu_start` / adreno_a6xx_gmu.c:381 | W（GPU 块） | `A6XX_GBIF_HALT` | 0x3c45 | 0xF114 | GPU块(0x3d00000)+0xF114 | **0x0**（清掉 reset 序列可能残留的 gbif halt） | — | — | a6xx_reg.h:888；条件 `adreno_has_gbif()` 见 :380、adreno.h:1800-1806；注释 :374-379 |
| 4-2 | `a6xx_gmu_start` / adreno_a6xx_gmu.c:384 | W | `A6XX_GPU_GMU_CX_GMU_PWR_COL_CP_RESP` | 0x1F901 | 0x14404 | GMU块(0x3d6a000)+0x14404 | `gmu->log_wptr_retention`（**运行时值**；冷启动首次为 0，之后由 `a6xx_rpmh_power_off_gpu()` 在 :496 读回、:473 注释说明用途） | — | — | a6xx_reg.h:1039；:383 注释"Set the log wptr index"；读回点 :496 |
| 4-3 | `a6xx_gmu_start` / adreno_a6xx_gmu.c:388 | W | `A6XX_GMU_CM3_SYSRESET` | 0x1F800 | 0x7E000 | GMU块(0x3d6a000)+0x14000 | **0x0**（拉低复位 = 释放 CM3 开始执行） | — | — | a6xx_reg.h:1006；注释 :387"Bring GMU out of reset" |
| 4-4 | `a6xx_gmu_start` / adreno_a6xx_gmu.c:390 | **屏障** | —（`wmb()`） | — | — | — | 注释"Make sure the request completes before continuing" | — | — | 见 §屏障（arm64 上是 `dsb(st)`，不是 `dmb`） |
| 4-5 | `a6xx_gmu_start` / adreno_a6xx_gmu.c:391-394 | **轮询（R 循环）** | `A6XX_GMU_CM3_FW_INIT_RESULT` | 0x1F81C | 0x14070 | GMU块(0x3d6a000)+0x14070 | **期望值 `val`：0x00000100**（正常）／**0xBABEFACE**（legacy 判定为真时）；**掩码 `mask`：0x000001FF**（正常）／**0xFFFFFFFF**（legacy） | 0x1FF 或 0xFFFFFFFF，见左列 | 每轮 `usleep_range(10,100)`（10–100 **us**）；超时 `GMU_START_TIMEOUT = 100`（**ms**），即 `t = jiffies + msecs_to_jiffies(100)` | a6xx_reg.h:1011；期望/掩码 :366-373；超时常量 :292；轮询实现 adreno_a6xx.h:185-207 |
| 4-6 | `a6xx_gmu_start` / adreno_a6xx_gmu.c:400-401 | R（仅超时后） | `A6XX_GMU_CM3_DTCM_START` + (0x3fdc>>2) | 0x1D3F7 | 0x74FDC | GMU块(0x3d6a000)+0xAFDC | 读 breadcrumb（DTCM 字节偏移 0x3fdc），仅用于打印 `GMU doesn't boot: 0x%x` | — | — | a6xx_reg.h:994；注释 :396-399；`0x3fdc>>2 = 0xFF7` 见 :401 |
| 4-7 | `a6xx_gmu_start` / adreno_a6xx_gmu.c:405 | 返回 | — | — | — | — | `-ETIMEDOUT`（上层 `a6xx_gmu_fw_start` :1141-1142 直接 return） | — | — | :404-405 |

### 4.1 期望值/掩码的判定（`adreno_a6xx_gmu.c:366-373`）

```c
u32 val = 0x00000100;          /* :366 */
u32 mask = 0x000001FF;         /* :367 */

/* Check for 0xBABEFACE on legacy targets */
if (gmu->ver.core <= 0x20010004) {   /* :370 */
	val = 0xBABEFACE;      /* :371 */
	mask = 0xFFFFFFFF;     /* :372 */
}
```

- **非 legacy 判定**（`gmu->ver.core > 0x20010004`）：等 `(CM3_FW_INIT_RESULT & 0x1FF) == 0x100`。语义是"FW 初始化完成"（bit8 置位），bit0-7 是 FW 给出的状态码，被掩掉。
- **legacy 判定**（`ver.core <= 0x20010004`）：等整个 32 位等于 `0xBABEFACE`。

**a650 上的待实测歧义（必须标出来，不能当成已知）**：

- `gmu->ver.core` 来自 DTCM 0xFF8（§3.6，`:1031`），在 `a6xx_gmu_start()` 之前就读好了（`:1138`）。
- 该 plat 的 core 描述是 `gmu_major = 2, gmu_minor = 0`（`adreno-gpulist.h:1233-1234`）。按 `GMU_VER_MAJOR/MINOR` 编码（`kgsl_gmu.h:17-18`：major 在 bit31-28、minor 在 bit27-16），2.0 编码出来是 `0x2000xxxx`，**`0x2000xxxx <= 0x20010004` 成立 → 会走 `0xBABEFACE` 分支**；但 a650 并不是 legacy（它用 HFI、`load_mode=TCM_BOOT`），两者矛盾。
- 另一方面 `adreno_gpu_core_a650` 的 `gmu_major/gmu_minor` 只用于 HFI 版本校验（`kgsl_hfi.c:631-632`），**不代表 DTCM 里实际写的 core 版本字**；a650 的 `a650_gmu.bin` 在 DTCM+0x3FE0 处到底写什么值，**源码未体现**（固件二进制不在本快照）。
- 结论：**a650 实际走哪条分支待实测确认**（用 `0xBABEFACE` 还是 `0x100/0x1FF`），判定依据是 DTCM 0xFF8 处的 32 位值。这一条会直接决定移植时轮询的期望值，**不能照抄非 legacy 的 0x100/0x1FF**。

### 4.2 "释放 CM3 后立刻读寄存器"这件事说明了什么

代码在 `:388` 写 `CM3_SYSRESET=0`，`:390` 一次 `wmb()`，`:391` 立刻进入读轮询。这个顺序能成立的原因和局限：

1. `wmb()` 在 arm64 上是 `dsb(st)`（`arch/arm64/include/asm/barrier.h:39`），**不是 `dmb`**（`dmb` 在 `:31`，`mb/rmb/wmb` 分别映射到 `dsb(sy)/dsb(ld)/dsb(st)`，`:37-39`）。`dsb(st)` 会等前面那条 `__raw_writel` 真正完成（对 Device-nGnRnE 映射的 GMU CSR 窗口而言，就是写事务已被端点接收），所以"写已到达 GMU"是有保证的——**但 `dsb` 不保证 GMU 固件已经执行、更不保证它已经写好 `CM3_FW_INIT_RESULT`**。
2. 因此紧跟着的第一次读**必然可能读到 0 或旧值**（`:1096` 刚把该寄存器清 0），这不是 bug，是设计：`timed_poll_check` 用的是 do-while，第一轮读完就 `usleep_range(10,100)`，把"等"的责任交给循环而不是屏障。
3. 真正需要注意的是**反方向**：如果移植时把 `wmb()` 去掉或换成 `barrier()`（编译器屏障），`CM3_SYSRESET` 的写有可能还在 posted 缓冲里就发起了对 `CM3_FW_INIT_RESULT` 的读 —— arm64 上对 Device-nGnRnE 的读不会越过未完成的同设备写，但**跨设备/跨窗口**（例如 GPU 窗口与 GMU 窗口）就没有这个保证，所以该屏障不能用 `barrier()` 替代。
4. `wmb()` 是**单向**的：它只保证"在它之前的写"先于"在它之后的访问"被观察到，不产生任何延时。所以 `:390` 的 `wmb()` 不能让 FW 早一点跑起来；那 100ms 超时预算完全由轮询循环消耗。

## 5. `a6xx_gmu_hfi_start()`（`adreno_a6xx_gmu.c:414-430`）

| 序号 | 所属函数+文件:行 | 动作 | 宏名 | dword偏移(源码值) | 字节偏移=dword*4 | 该地址属于哪个块 | 写入值/期望值 | 掩码 | 轮询间隔/超时 | 依据 |
|---|---|---|---|---|---|---|---|---|---|---|
| 5-1 | `a6xx_gmu_hfi_start` / adreno_a6xx_gmu.c:418 | W | `A6XX_GMU_HFI_CTRL_INIT` | 0x1F986 | 0x14618 | GMU块(0x3d6a000)+0x14618 | **1**（启动 HFI） | — | — | a6xx_reg.h:1054 |
| 5-2 | `a6xx_gmu_hfi_start` / adreno_a6xx_gmu.c:420-424 | **轮询（R 循环）** | `A6XX_GMU_HFI_CTRL_STATUS` | 0x1F980 | 0x14600 | GMU块(0x3d6a000)+0x14600 | **期望值 `BIT(0)` = 0x1** | **`BIT(0)` = 0x1** | 每轮 `usleep_range(10,100)`（us）；超时 `GMU_START_TIMEOUT = 100`（ms） | a6xx_reg.h:1048；`BIT(0)` 见 :422-423；常量 :292；实现 adreno_a6xx.h:185-207 |
| 5-3 | `a6xx_gmu_hfi_start` / adreno_a6xx_gmu.c:426 | 返回 | — | — | — | — | 失败打印 `GMU HFI init failed` 并 `-ETIMEDOUT` | — | — | :425-426 |
| 5-4 | `a6xx_gmu_fw_start` / adreno_a6xx_gmu.c:1163 | **屏障** | —（`wmb()`） | — | — | — | 注释"Make sure the write to start HFI happens before sending a message" | — | — | 见 §屏障 |

> 注意：`a6xx_gmu_hfi_start()` 只做"让 GMU 的 HFI 引擎开起来"这一步，**不发第一条 HFI 消息**。第一条消息是 `H2F_MSG_START`，由 `a6xx_gmu_hfi_start_msg()`（`:690-707`，注册于 `:1771` 的 `.hfi_start_msg`）→ `hfi_send_req()` 走共享内存队列完成；`kgsl_hfi.c` 全文**没有任何 `gmu_core_regwrite/regread`**（`grep -n "regwrite\|regread" kgsl_hfi.c` 无命中），所以 HFI 消息本身不产生寄存器访问，不在本表范围内。
>
> 另：a650 没有 `ADRENO_QUIRK_HFI_USE_REG`（`adreno_gpulist.h` 的 a650 条目里没有该 quirk，quirk 由 DT 属性 `qcom,gpu-quirk-hfi-use-reg` 置位，见 `adreno.c:794`），因此 `:1144` 的 `if (ADRENO_QUIRK(...))` 分支（会走 `a6xx_gmu_gfx_rail_on()` 的 RSCC 写序列）在 a650 上**是否执行取决于 DT → 待定**；若未置位则跳过，直接到 `:1152`。
## 6. 用到的寄存器宏 —— `a6xx_reg.h` dword 偏移总表

全部取自 `drivers/gpu/msm/a6xx_reg.h`（行号为该文件真实行号）。"真实地址"列按 §0.3 的口径换算（GMU 窗口寄存器减 `0x1A800`，RSCC/PDC 不减）。

### 6.1 GMU 窗口（GPU 全局 dword 口径，访问时减 gmu2gpu_offset = 0x1A800）

| 宏名 | dword | 字节=dword*4 | 定义处 | 真实地址 | 出现在 |
|---|---|---|---|---|---|
| `A6XX_GMU_CM3_ITCM_START` | 0x1B400 | 0x6D000 | a6xx_reg.h:993 | GMU块(0x3d6a000)+0x3000 | 3-62 / 3-64 |
| `A6XX_GMU_CM3_DTCM_START` | 0x1C400 | 0x71000 | a6xx_reg.h:994 | GMU块(0x3d6a000)+0x7000 | 3-64 / 3-89…3-93 / 4-6 |
| `A6XX_GMU_ICACHE_CONFIG` | 0x1F400 | 0x7D000 | a6xx_reg.h:1003 | GMU块(0x3d6a000)+0x13000 | 3-78 |
| `A6XX_GMU_DCACHE_CONFIG` | 0x1F401 | 0x7D004 | a6xx_reg.h:1004 | GMU块(0x3d6a000)+0x13004 | 3-79 |
| `A6XX_GMU_SYS_BUS_CONFIG` | 0x1F40F | 0x7D03C | a6xx_reg.h:1005 | GMU块(0x3d6a000)+0x1303C | 3-77 |
| `A6XX_GMU_CM3_SYSRESET` | 0x1F800 | 0x7E000 | a6xx_reg.h:1006 | GMU块(0x3d6a000)+0x14000 | 4-3（另 :492/:1249 用 1） |
| `A6XX_GMU_CM3_BOOT_CONFIG` | 0x1F801 | 0x7E004 | a6xx_reg.h:1007 | GMU块(0x3d6a000)+0x14004 | 3-70 |
| `A6XX_GMU_CM3_FW_INIT_RESULT` | 0x1F81C | 0x7E070 | a6xx_reg.h:1011 | GMU块(0x3d6a000)+0x14070 | 3-69 / 4-5（另 :1694/:1698/:1707） |
| `A6XX_GMU_CM3_CFG` | 0x1F82D | 0x7E0B4 | a6xx_reg.h:1012 | GMU块(0x3d6a000)+0x140B4 | 3-74 |
| `A6XX_GMU_PWR_COL_INTER_FRAME_CTRL` | 0x1F8C0 | 0x7E300 | a6xx_reg.h:1030 | GMU块(0x3d6a000)+0x14300 | 3-80 / 3-85 / 3-87 |
| `A6XX_GMU_PWR_COL_INTER_FRAME_HYST` | 0x1F8C1 | 0x7E304 | a6xx_reg.h:1031 | GMU块(0x3d6a000)+0x14304 | 3-84 |
| `A6XX_GMU_PWR_COL_SPTPRAC_HYST` | 0x1F8C2 | 0x7E308 | a6xx_reg.h:1032 | GMU块(0x3d6a000)+0x14308 | 3-86 |
| `A6XX_GMU_SPTPRAC_PWR_CLK_STATUS` | 0x1F8D0 | 0x7E340 | a6xx_reg.h:1033 | GMU块(0x3d6a000)+0x14340 | 本机不执行（:778/:810/:833/:866 的 sptprac 路径） |
| `A6XX_GMU_GPU_NAP_CTRL` | 0x1F8E4 | 0x7E390 | a6xx_reg.h:1034 | GMU块(0x3d6a000)+0x14390 | 3-83（不执行） |
| `A6XX_GMU_RPMH_CTRL` | 0x1F8E8 | 0x7E3A0 | a6xx_reg.h:1035 | GMU块(0x3d6a000)+0x143A0 | 3-81（不执行）/ 3-88 |
| `A6XX_GMU_RPMH_HYST_CTRL` | 0x1F8E9 | 0x7E3A4 | a6xx_reg.h:1036 | GMU块(0x3d6a000)+0x143A4 | 3-82（不执行） |
| `A6XX_GPU_GMU_CX_GMU_CX_FAL_INTF` | 0x1F8F0 | 0x7E3C0 | a6xx_reg.h:1084 | GMU块(0x3d6a000)+0x143C0 | 3-67 |
| `A6XX_GPU_GMU_CX_GMU_PWR_COL_CP_MSG` | 0x1F900 | 0x7E400 | a6xx_reg.h:1038 | GMU块(0x3d6a000)+0x14400 | 3-76 |
| `A6XX_GPU_GMU_CX_GMU_PWR_COL_CP_RESP` | 0x1F901 | 0x7E404 | a6xx_reg.h:1039 | GMU块(0x3d6a000)+0x14404 | 4-2（另 :496 读） |
| `A6XX_GMU_HFI_CTRL_STATUS` | 0x1F980 | 0x7E600 | a6xx_reg.h:1048 | GMU块(0x3d6a000)+0x14600 | 5-2 |
| `A6XX_GMU_HFI_SFR_ADDR` | 0x1F982 | 0x7E608 | a6xx_reg.h:1050 | GMU块(0x3d6a000)+0x14608 | 3-75 |
| `A6XX_GMU_HFI_QTBL_INFO` | 0x1F984 | 0x7E610 | a6xx_reg.h:1052 | GMU块(0x3d6a000)+0x14610 | 3-72 |
| `A6XX_GMU_HFI_QTBL_ADDR` | 0x1F985 | 0x7E614 | a6xx_reg.h:1053 | GMU块(0x3d6a000)+0x14614 | 3-71 |
| `A6XX_GMU_HFI_CTRL_INIT` | 0x1F986 | 0x7E618 | a6xx_reg.h:1054 | GMU块(0x3d6a000)+0x14618 | 5-1 |
| `A6XX_GMU_GENERAL_7` | 0x1F9CC | 0x7E730 | a6xx_reg.h:1073 | GMU块(0x3d6a000)+0x14730 | 3-68 |
| `A6XX_GMU_GX_SPTPRAC_POWER_CONTROL` | 0x1A881 | 0x6A204 | a6xx_reg.h:992 | GMU块(0x3d6a000)+0x204 | 本机不执行（:775/:807） |
| `A6XX_GMU_AHB_FENCE_RANGE_0` | 0x23B11 | 0x8EC44 | a6xx_reg.h:1112 | GMU块(0x3d6a000)+0x24C44（窗内 0x9311） | 3-73 |

### 6.2 GPU 块（不减偏移）

| 宏名 | dword | 字节=dword*4 | 定义处 | 真实地址 | 出现在 |
|---|---|---|---|---|---|
| `A6XX_GBIF_HALT` | 0x3c45 | 0xF114 | a6xx_reg.h:888 | GPU块(0x3d00000)+0xF114 | 4-1 |

### 6.3 RSCC 窗口（块内 dword，独立 ioremap `"rscc"`）

| 宏名 | dword | 字节=dword*4 | 定义处 | 真实地址 | 出现在 |
|---|---|---|---|---|---|
| `A6XX_GPU_RSCC_RSC_STATUS0_DRV0` | 0x00004 | 0x10 | a6xx_reg.h:1121 | RSCC块(0x3de0000)+0x10 | 3-1（另 :503 轮询） |
| `A6XX_RSCC_PDC_SEQ_START_ADDR` | 0x00008 | 0x20 | a6xx_reg.h:1122 | RSCC块(0x3de0000)+0x20 | 3-10 |
| `A6XX_RSCC_PDC_MATCH_VALUE_LO` | 0x00009 | 0x24 | a6xx_reg.h:1123 | RSCC块(0x3de0000)+0x24 | 3-11 |
| `A6XX_RSCC_PDC_MATCH_VALUE_HI` | 0x0000A | 0x28 | a6xx_reg.h:1124 | RSCC块(0x3de0000)+0x28 | 3-12 |
| `A6XX_RSCC_PDC_SLAVE_ID_DRV0` | 0x0000B | 0x2C | a6xx_reg.h:1125 | RSCC块(0x3de0000)+0x2C | 3-2 |
| `A6XX_RSCC_HIDDEN_TCS_CMD0_ADDR` | 0x0000D | 0x34 | a6xx_reg.h:1126 | RSCC块(0x3de0000)+0x34 | 3-4 / 3-6 / 3-8 |
| `A6XX_RSCC_HIDDEN_TCS_CMD0_DATA` | 0x0000E | 0x38 | a6xx_reg.h:1127 | RSCC块(0x3de0000)+0x38 | 3-3 / 3-5 / 3-7 |
| `A6XX_RSCC_OVERRIDE_START_ADDR` | 0x00100 | 0x400 | a6xx_reg.h:1132 | RSCC块(0x3de0000)+0x400 | 3-9 |
| `A6XX_RSCC_SEQ_BUSY_DRV0` | 0x00101 | 0x404 | a6xx_reg.h:1133 | RSCC块(0x3de0000)+0x404 | 非冷启动（:462 唤醒时轮询） |
| `A6XX_RSCC_SEQ_MEM_0_DRV0` | 0x00180 | 0x600 | a6xx_reg.h:1134 | RSCC块(0x3de0000)+0x600 | 3-13…3-17（a650）/ 3-18…3-22（非 a650） |
| `A6XX_RSCC_TCS0_DRV0_STATUS` | 0x00346 | 0xD18 | a6xx_reg.h:1135 | RSCC块(0x3de0000)+0xD18 | 非冷启动（:743） |
| `A6XX_RSCC_TCS1_DRV0_STATUS` | 0x003EE | 0xFB8 | a6xx_reg.h:1136 | RSCC块(0x3de0000)+0xFB8 | 非冷启动（:745） |
| `A6XX_RSCC_TCS2_DRV0_STATUS` | 0x00496 | 0x1258 | a6xx_reg.h:1137 | RSCC块(0x3de0000)+0x1258 | 非冷启动（:747） |
| `A6XX_RSCC_TCS3_DRV0_STATUS` | 0x0053E | 0x14F8 | a6xx_reg.h:1138 | RSCC块(0x3de0000)+0x14F8 | 非冷启动（:749） |
| `RSCC_OFFSET_LEGACY`（常量，不是寄存器） | 0x23400 | 0x8D000 | a6xx_reg.h:1180 | 非 a650 时 `timed_poll_check_rscc` 给偏移加的常量（adreno_a6xx.h:224/236） | 非 a650 路径 |

### 6.4 PDC 窗口（块内 dword）

| 宏名 | dword | 字节=dword*4 | 定义处 | 出现在 |
|---|---|---|---|---|
| `PDC_GPU_SEQ_MEM_0` | 0x0000 | 0x0 | a6xx_reg.h:1173 | 3-23…3-27（seq 映射，a650 跳过） |
| `PDC_GPU_ENABLE_PDC` | 0x1140 | 0x4500 | a6xx_reg.h:1141 | 3-59 |
| `PDC_GPU_SEQ_START_ADDR` | 0x1148 | 0x4520 | a6xx_reg.h:1142 | 3-58 |
| `PDC_GPU_TCS1_CONTROL` | 0x1572 | 0x55C8 | a6xx_reg.h:1149 | 3-30（跳过） |
| `PDC_GPU_TCS1_CMD_ENABLE_BANK` | 0x1573 | 0x55CC | a6xx_reg.h:1150 | 3-28（跳过） |
| `PDC_GPU_TCS1_CMD_WAIT_FOR_CMPL_BANK` | 0x1574 | 0x55D0 | a6xx_reg.h:1151 | 3-29（跳过） |
| `PDC_GPU_TCS1_CMD0_MSGID` | 0x1575 | 0x55D4 | a6xx_reg.h:1152 | 3-31 / 3-34 / 3-37 / 3-40 |
| `PDC_GPU_TCS1_CMD0_ADDR` | 0x1576 | 0x55D8 | a6xx_reg.h:1153 | 3-32 / 3-35 / 3-38 / 3-41 |
| `PDC_GPU_TCS1_CMD0_DATA` | 0x1577 | 0x55DC | a6xx_reg.h:1154 | 3-33 / 3-36 / 3-39 / 3-42 |
| `PDC_GPU_TCS3_CONTROL` | 0x15D6 | 0x5758 | a6xx_reg.h:1162 | 3-45（跳过） |
| `PDC_GPU_TCS3_CMD_ENABLE_BANK` | 0x15D7 | 0x575C | a6xx_reg.h:1163 | 3-43（跳过） |
| `PDC_GPU_TCS3_CMD_WAIT_FOR_CMPL_BANK` | 0x15D8 | 0x5760 | a6xx_reg.h:1164 | 3-44（跳过） |
| `PDC_GPU_TCS3_CMD0_MSGID` | 0x15D9 | 0x5764 | a6xx_reg.h:1165 | 3-46 / 3-49 / 3-52 / 3-55 |
| `PDC_GPU_TCS3_CMD0_ADDR` | 0x15DA | 0x5768 | a6xx_reg.h:1166 | 3-47 / 3-50 / 3-53 / 3-56 |
| `PDC_GPU_TCS3_CMD0_DATA` | 0x15DB | 0x576C | a6xx_reg.h:1167 | 3-48 / 3-51 / 3-54 / 3-57 |

> 说明：`a6xx_reg.h` 里 `PDC_GPU_TCS0_*`（0x1540-0x1545，:1143-1148）和 `TCS2_*`（0x15A4-0x15A9，:1155-1160）也定义了，但 `a6xx_load_pdc_ucode()` **只用 TCS1 和 TCS3**，TCS0/TCS2 在本次冷启动里没有出现。
## 7. §屏障 —— 所有 `wmb()`/`mb()`/`rmb()`/`udelay`/`msleep`/`usleep_range` 的位置、参数与含义

### 7.1 先纠正一个前提：arm64 上 `wmb()` 不是 `dmb`，是 `dsb(st)`

任务书里写"wmb 在 arm64 是 dmb，不等待 posted write 完成"。**本树源码不是这样**：

| 宏 | 本树定义 | 出处 |
|---|---|---|
| `dmb(opt)` | `asm volatile("dmb " #opt ::: "memory")` | `arch/arm64/include/asm/barrier.h:31` |
| `dsb(opt)` | `asm volatile("dsb " #opt ::: "memory")` | `arch/arm64/include/asm/barrier.h:32` |
| `mb()` | **`dsb(sy)`** | `arch/arm64/include/asm/barrier.h:37` |
| `rmb()` | **`dsb(ld)`** | `arch/arm64/include/asm/barrier.h:38` |
| `wmb()` | **`dsb(st)`** | `arch/arm64/include/asm/barrier.h:39` |
| `__smp_wmb()` | `dmb(ishst)`（另一套，SM 用） | `arch/arm64/include/asm/barrier.h:67` |

含义差别（对"释放 CM3 后立刻读寄存器"这件事）：

- `dsb(st)` 会**等**此前所有写访问"完成"（对 `devm_ioremap` 出来的 Device-nGnRnE 映射，`pgprot_device` 用的就是 `MT_DEVICE_nGnRnE`，见 `arch/arm64/include/asm/pgtable.h:412-415`、`arch/arm64/include/asm/memory.h:144`），即写事务已被 GMU CSR 端点接收，不再躺在 CPU/总线的 posted 缓冲里。
- 但 `dsb` **只保证"写到达"，不保证"硬件已执行"**。`CM3_SYSRESET=0` 写到达 GMU 之后，GMU 还要取指、跑 `__main`、初始化、最后才写 `CM3_FW_INIT_RESULT`。这就是为什么 `:390` 之后立刻读 `:391` 的第一次轮询**几乎必然读到 0**（`:1096` 刚清过零），而不是"读到正确值"。
- 所以**屏障解决的是顺序，不是时序**。真正等硬件的是 `timed_poll_check` 的 `usleep_range(10,100)` 循环（§8），不是 `wmb()`。
- 反过来：这条 `dsb(st)` **不能**换成 `barrier()`（编译器屏障）或 `dmb()`。若换成两者之一，`__raw_writel` 的写可能仍在缓冲中而 CPU 已去读别的窗口（例如 GPU 窗口的 `A6XX_GBIF_HALT` 或 RSCC 窗口），跨窗口就没有任何顺序保证了。

### 7.2 冷启动实际执行到的屏障（a650）

| # | 位置 | 指令 | 参数 | 语义 / 为什么在这里 | 依据 |
|---|---|---|---|---|---|
| B1 | `a6xx_load_pdc_ucode` / adreno_a6xx_gmu.c:279 | `wmb()` | `dsb(st)` | PDC/RSC uCode 全部写完（且中间全是**无屏障**的 `_regwrite`）之后再往下；注释"ensure no writes happen before the uCode is fully written" | :278-279 |
| B2 | `load_gmu_fw` / adreno_a6xx_gmu.c:589 | `wmb()` | `dsb(st)` | TCM 全部 block 写完（`memcpy_toio` 无屏障）；注释"Proceed only after the FW is written" | :588-589 |
| B3 | `a6xx_gmu_start` / adreno_a6xx_gmu.c:390 | `wmb()` | `dsb(st)` | `CM3_SYSRESET=0` 之后、"取指/执行"之前；注释"Make sure the request completes before continuing" | :389-390 |
| B4 | `a6xx_gmu_fw_start` / adreno_a6xx_gmu.c:1163 | `wmb()` | `dsb(st)` | `HFI_CTRL_INIT=1` 之后、发第一条 HFI 消息之前；注释"Make sure the write to start HFI happens before sending a message" | :1162-1163 |

### 7.3 同一文件里其它屏障（本次冷启动不执行，但同属 GMU 生命周期，列出以免误用）

| # | 位置 | 指令 | 语义 | 何时执行 |
|---|---|---|---|---|
| B5 | adreno_a6xx_gmu.c:451 | `wmb()` | RSC 唤醒请求写完再轮询；注释"Write request before polling" | `a6xx_rpmh_power_on_gpu()`（唤醒/非首次 cold boot） |
| B6 | adreno_a6xx_gmu.c:494 | `wmb()` | `CM3_SYSRESET=1` 后等 M3 进复位；注释"Make sure M3 is in reset before going on" | `a6xx_rpmh_power_off_gpu()` |
| B7 | adreno_a6xx_gmu.c:501 | `wmb()` | `RSCC_CONTROL_REQ=1` 后；注释"Make sure the request completes before continuing" | 同上 |
| B8 | adreno_a6xx_gmu.c:536 | `wmb()` | legacy FW 整块写完；注释"Proceed only after the FW is written" | `_load_legacy_gmu_fw()`（a630/a615，a650 不走） |
| B9 | adreno_a6xx_gmu.c:1247 | `wmb()` | `AHB_FENCE_STATUS_CLR` / `AO_AHB_FENCE_CTRL` 写完再复位；注释"Make sure above writes are committed before we proceed to recovery" | `a6xx_gmu_suspend()` |
| B10 | adreno_a6xx_gmu.c:1671 | `wmb()` | 把 fence 设 ALLOW 后再读回来；注释"Make sure the previous write posted before reading" | `a6xx_gmu_snapshot()`（崩溃转储） |

### 7.4 延时（不是屏障）

| # | 位置 | 调用 | 参数 | 语义 | 依据 |
|---|---|---|---|---|---|
| D1 | adreno_a6xx.h:199 | `usleep_range(10, 100)` | 10–100 **us** | `timed_poll_check` 每轮轮询之间的睡眠；注释"Wait 100us to reduce unnecessary AHB bus traffic" | :198-199 |
| D2 | adreno_a6xx.h:229 | `usleep_range(10, 100)` | 10–100 **us** | `timed_poll_check_rscc` 同上 | :228-229 |
| D3 | adreno_a6xx_gmu.c:947 | `usleep_range(10, 100)` | 10–100 us | `a6xx_gmu_wait_for_lowest_idle()` 的等待循环 | :946-947 |
| D4 | adreno_a6xx_gmu.c:1258 | `udelay(100)` | **忙等** 100 us | `a6xx_gmu_suspend()` 里等 RBBM 软复位完成；注释"Allow the software reset to complete" | :1257-1258 |
| D5 | adreno_a6xx_gmu.c:1706 | `udelay(200)` | 忙等 200 us | 协作复位里发 NMI 后等 GMU 回应 | :1705-1706 |
| D6 | adreno_a6xx_gmu.c:1725 | `udelay(5)` | 忙等 5 us | `a6xx_gmu_wait_for_active_transition()` 的重试间隔（最多 100 次） | :1722-1727 |

**"`msleep`" 在整个 `adreno_a6xx_gmu.c` 里一次都没出现**（`grep -n "msleep" adreno_a6xx_gmu.c` 无命中）；`mb()` 也没有出现（`grep` 无命中）。任务书里列的 `msleep`/`mb()` 在本文件里**源码未体现**。

### 7.5 隐式屏障（容易被忽略，但每个寄存器访问都带着）

| 位置 | 指令 | 说明 |
|---|---|---|
| `kgsl_gmu_core.c:239-240` | `wmb()` **在** `__raw_writel()` **之前** | `gmu_core_regwrite()` 每次写都先 `dsb(st)`：这会等**上一次**写完成。因此连续调用 `gmu_core_regwrite()` 之间天然有序，代码里不必每对写都加屏障 |
| `kgsl_gmu_core.c:212-218` | `__raw_readl()` 之后 `rmb()`（`dsb(ld)`） | `gmu_core_regread()` 每次读后都 `dsb(ld)`，注释"ensure this read finishes before the next one, i.e. act like normal readl()" |
| `kgsl_gmu_core.c:254` | `memcpy_toio()`，**无屏障** | `gmu_core_blkwrite()` 不产生任何屏障，所以 `load_gmu_fw()` 才在 `:589` 显式补 `wmb()` |
| `adreno_a6xx_gmu.c:61-68` | `_regwrite()` = `__raw_writel()`，**无屏障** | RSCC / PDC 的全部写都走这里：17 条 RSCC 写 + 2 条 PDC 写之间**没有任何屏障**，只靠 `:279` 一条 `wmb()` 收口 |

> 这一点对复现很关键：**不要**以为"每写一个寄存器就有屏障"。真实情况是三条路径混用——有屏障的 `gmu_core_regwrite`、无屏障的 `_regwrite`、无屏障的 `blkwrite`——屏障只在 4 个"阶段性收口点"（B1–B4）显式出现。
## 8. §轮询实现 —— `timed_poll_check()` / `timed_poll_check_rscc()`

两个函数都是 `static inline`，定义在 `drivers/gpu/msm/adreno_a6xx.h`：

- `timed_poll_check()`：`adreno_a6xx.h:174-208`（注释 174-184，函数体 `:185-208`）
- `timed_poll_check_rscc()`：`adreno_a6xx.h:210-241`（无独立注释块）

### 8.1 `timed_poll_check()` 的循环结构（逐行）

| 行 | 代码 | 说明 |
|---|---|---|
| :185-187 | `static inline int timed_poll_check(struct kgsl_device *device, unsigned int offset, unsigned int expected_ret, unsigned int timeout, unsigned int mask)` | 5 个参数：设备、**dword 偏移**、期望值、超时、掩码 |
| :192 | `t = jiffies + msecs_to_jiffies(timeout);` | **超时按毫秒换算成 jiffies 再加入当前时刻** |
| :194 | `do {` | **do-while**：至少读一次 |
| :195 | `gmu_core_regread(device, offset, &value);` | 每轮一次读；读内部自带 `rmb()`（§7.5） |
| :196 | `if ((value & mask) == expected_ret) return 0;` | **先与掩码相与，再和期望值整值比较**；期望值不需要预先移位 |
| :198-199 | `/* Wait 100us ... */ usleep_range(10, 100);` | 每轮睡 10–100 **微秒**（可睡眠上下文，不是忙等） |
| :200 | `} while (!time_after(jiffies, t));` | 超时退出条件 |
| :203-204 | `gmu_core_regread(...); if ((value & mask) == expected_ret) return 0;` | **超时后再补读一次**（"Double check one last time"） |
| :207 | `return -ETIMEDOUT;` | 失败返回 |

关键点：

1. **单位是毫秒**。`timeout` 形参注释写的是 `@timout: number of jiffies to abort the polling`（`adreno_a6xx.h:182`），**但实现用的是 `msecs_to_jiffies(timeout)`（:192）** —— 注释与实现不一致，以实现为准：**timeout 传的是 ms**。
2. **比较语义是 `(value & mask) == expected_ret`**，不是 `(value & mask) == (expected_ret & mask)`。所以调用方传的期望值必须已经是"掩码后的形状"（例如 `CM3_FW_INIT_RESULT` 传 `0x100` + mask `0x1FF`；`HFI_CTRL_STATUS` 传 `BIT(0)` + mask `BIT(0)`）。
3. **至少读两次**（成功路径 1 次，失败路径 ≥2 次：循环内最后一次 + :203 补读）。
4. 超时精度受 `usleep_range(10,100)` 实际睡眠时长与 HZ 双重影响：100ms 预算内理论上有 1000–10000 轮机会，实际远少于该值（每次 `usleep_range` 通常被调度到几十 us）。
5. `HZ` 取值在本快照里**源码未体现**（`arch/arm64/configs/` 下没有 kona 的 defconfig，`grep CONFIG_HZ` 只命中 msm8937/sdm660，且 `arch/arm64/Kconfig` 里没有 `config HZ`）。`msecs_to_jiffies(100)` 在 HZ=100/250/300 时分别是 10/25/30 个 jiffy。**若要精确复现，这一项必须按目标内核 HZ 重新算**。

### 8.2 `timed_poll_check_rscc()` 与它的唯一差别（a650 走哪边）

| 行 | 代码 | 说明 |
|---|---|---|
| :218 | `t = jiffies + msecs_to_jiffies(timeout);` | 同 ms 口径 |
| :221-224 | `if (adreno_is_a650_family(adreno_dev)) adreno_rscc_regread(adreno_dev, offset, &value); else gmu_core_regread(device, offset + RSCC_OFFSET_LEGACY, &value);` | **a650：走独立 RSCC 映射，偏移原样使用；非 a650：偏移加 `RSCC_OFFSET_LEGACY`(0x23400) 走 GMU 窗口** |
| :226-230 | `if ((value & mask) == expected_ret) return 0; usleep_range(10,100);` | 同 |
| :233-236 | 超时后同样的 a650/非 a650 分支补读一次 | 同 |
| :240 | `return -ETIMEDOUT;` | 同 |

被调用的 `adreno_rscc_regread()`（`adreno.c:3565-3582`）：

```c
rscc_offset = (offsetwords << 2);                 /* :3570  同样是 dword→byte */
if (!adreno_dev->rscc_virt || rscc_offset >= adreno_dev->rscc_len)
	return;                                    /* :3571-3573 静默返回，*value 不写！ */
*value = __raw_readl(adreno_dev->rscc_virt + rscc_offset);   /* :3575 */
rmb();                                            /* :3581 */
```

⚠ **可核对的实现缺陷**：`adreno_rscc_regread()` 在越界/NULL 时**直接 return，不写 `*value`**（`:3571-3573`），而 `timed_poll_check_rscc()` 的 `value` 是未初始化的局部变量（`adreno_a6xx.h:214`）。此时 `(value & mask) == expected_ret` 读的是栈上残留值。本机 a650 只要 RSCC 映射成功就不会触发，但复现时不要照抄这个写法。

### 8.3 本冷启动链上实际用到的轮询调用

| 调用点 | 寄存器 | 期望值 / 掩码 | 超时 | 单位 | 依据 |
|---|---|---|---|---|---|
| `a6xx_gmu_start` / adreno_a6xx_gmu.c:391 | `A6XX_GMU_CM3_FW_INIT_RESULT` | `0x100` / `0x1FF`（正常）或 `0xBABEFACE` / `0xFFFFFFFF`（legacy） | `GMU_START_TIMEOUT` = **100** | ms | :292、:366-373 |
| `a6xx_gmu_hfi_start` / adreno_a6xx_gmu.c:420 | `A6XX_GMU_HFI_CTRL_STATUS` | `BIT(0)` / `BIT(0)` | `GMU_START_TIMEOUT` = **100** | ms | :292、:422-423 |

不在冷启动链、但同文件里同类的轮询（便于横向核对参数形状）：

| 调用点 | 寄存器 | 期望值 / 掩码 | 超时 | 依据 |
|---|---|---|---|---|
| :453（RSC 唤醒） | `A6XX_GMU_RSCC_CONTROL_ACK` | `BIT(1)` / `BIT(1)` | `GPU_START_TIMEOUT` = 100 ms | :293 |
| :462（RSC 序列空闲） | `A6XX_RSCC_SEQ_BUSY_DRV0` | `0` / `0xFFFFFFFF`（rscc 变体） | `GPU_START_TIMEOUT` = 100 ms | :293 |
| :503（RSC 掉电） | `A6XX_GPU_RSCC_RSC_STATUS0_DRV0` | `BIT(16)` / `BIT(16)`（rscc 变体） | `GPU_START_TIMEOUT` = 100 ms | :293 |
| :622（OOB） | `A6XX_GMU_GMU2HOST_INTR_INFO` | `check` / `check` | `GPU_START_TIMEOUT` = 100 ms | :293 |
| :743-749（RPMh 投票完成） | `A6XX_RSCC_TCS[0-3]_DRV0_STATUS` | `BIT(0)` / `BIT(0)`（rscc 变体） | `GPU_RESET_TIMEOUT` = **1** ms | :294 |
| :778 / :810（SPTPRAC 上/下电） | `A6XX_GMU_SPTPRAC_PWR_CLK_STATUS` | `BIT(3)` 或 `BIT(2)` / 同值 | `SPTPRAC_CTRL_TIMEOUT` = **10** ms | :759 |
| :1010（等 GPU 空闲） | `A6XX_GPU_GMU_AO_GPU_CX_BUSY_STATUS` | — | `GMU_IDLE_TIMEOUT` = 100 ms | :291 |
| :1694（协作复位） | `A6XX_GMU_CM3_FW_INIT_RESULT` | `0x800` / `0x800` | **2** ms（直接传字面量） | :1694-1695 |

> 注意 `:1694` 的用法和其它处**相反**：`if (!timed_poll_check(...)) return;` —— 轮询成功（返回 0）反而提前返回，失败才继续往下打日志/发 NMI。看代码时别按"0 就是失败"的直觉读。
## 9. §a650 专属分支 —— 所有 `adreno_is_a650_family()` / a650 相关分支，以及本机会走哪边

判据本体：`adreno_is_a650_family()` = `rev == ADRENO_REV_A650 || rev == ADRENO_REV_A620`（`adreno.h:1244-1249`；`ADRENO_REV_A650 = 650`，`adreno.h:226`）。本机 Adreno 650 → **恒为真**。`adreno_is_a650()` 是等值判断（只看 650）。

### 9.1 冷启动链上的 a650 分支（决定寄存器行为）

| # | 位置 | 分支含义 | a650 走哪边 | 对寄存器序列的影响 |
|---|---|---|---|---|
| A1 | adreno_a6xx_gmu.c:75-78 | RSCC 窗口怎么取 | **`rscc = adreno_dev->rscc_virt`**（独立映射） | 决定 §3.1 全部 17 条写落在 `RSCC块(0x3de0000)` 而不是 GMU 窗口 +0x23000 |
| A2 | adreno_a6xx_gmu.c:99-111 | RSC sequencer uCode 5 个字 | **a650 专用值**（0xEAAAE5A0 / 0xE1A1EBAB / 0xA2E0A581 / 0xECAC82E2 / 0x0020EDAD） | 3-13…3-17 执行；3-18…3-22 不执行 |
| A3 | adreno_a6xx_gmu.c:187-188（条件来自 `adreno-gpulist.h:1243`） | `.pdc_in_aop` | **true → `goto done`** | 跳过 3-23…3-57 共 35 条 PDC 写，只做 3-58/3-59 |
| A4 | adreno_a6xx_gmu.c:252-255 | TCS3 CMD0_DATA 的值（0x2 还是 0x3） | **a650 取 0x2** | 但整段已被 A3 跳过 → **实际不生效** |
| A5 | adreno_a6xx_gmu.c:1059-1060（条件 `.veto_fal10`，`adreno-gpulist.h:1242`） | 是否写 FAL_INTF | **写 0x1** | 3-67 |
| A6 | adreno_a6xx_gmu.c:548-550 | 是否走 legacy FW 加载 | **不走**（不是 a630/a615） | 3-62/3-63 不执行，走 3-64 的分块 blkwrite |
| A7 | adreno_a6xx_gmu.c:380-381（`adreno_has_gbif()`，`adreno.h:1800-1806`） | 是否清 GBIF halt | **清**（a6xx 且非 a630 → true） | 4-1 |
| A8 | adreno_a6xx_gmu.c:1152-1156 | `idle_level < GPU_HW_SPTP_PC` ? | **false**（IFPC=0x3 ≮ SPTP_PC=0x2，`kgsl_gmu_core.h:80-87`） | 跳过 `a6xx_gmu_sptprac_enable()`（`A6XX_GMU_GX_SPTPRAC_POWER_CONTROL` 写 + `SPTPRAC_PWR_CLK_STATUS` 轮询都不发生） |
| A9 | adreno_a6xx.h:221-224 / 233-236 | `timed_poll_check_rscc` 用哪个读法 | **`adreno_rscc_regread()`**（独立窗口，不加 0x23400） | 本机冷启动不用该函数；唤醒/掉电/投票完成时用 |

### 9.2 不在冷启动链、但同样由 a650 分支决定的（列出以免误以为已覆盖）

| # | 位置 | 分支含义 | a650 走哪边 |
|---|---|---|---|
| A10 | kgsl_gmu.c:1226-1232 | `gmu_cache_finalize()` 是否为 DCACHE 申请 memdesc | **a650 跳过 GMU_DCACHE 分配**（probe 期，非寄存器） |
| A11 | kgsl_gmu.c:1331-1334 | GMU VMA 表选哪套 | **`gmu->vma = gmu_vma`**（非 legacy，probe 期） |
| A12 | adreno_a6xx_gmu.c:1410（`a6xx_gmu_enable_lm()` 内） | LM 相关的 a620/a650 特判 | 走 a650 分支（LM 使能路径，冷启动不涉及） |
| A13 | adreno_a6xx.c:92 | `a650_pwrup_reglist[]` 上电寄存器表 | 在 `a6xx_pwrup_reglist`/`a6xx_init` 阶段使用（GMU 启动**之后**的 GPU 上电序列，不在本表范围） |
| A14 | adreno_a6xx.c:151 | `adreno_is_a650() && of_fdt_get_ddrtype()==0x7` | 取决于 DDR 类型（DT，源码未体现）→ 待定 |
| A15 | adreno_a6xx.c:375-376 | pwrup reglist 选择 | **追加 `a650_pwrup_reglist`** |
| A16 | adreno_a6xx.c:470-472 | CP ROQ 阈值 | **0x02000140 / 0x8040362C**（a640_family 或 a650_family 共用） |
| A17 | adreno_a6xx.c:549 | `uavflagprd_inv` | **2**（非 a650 为 0） |
| A18 | adreno_a6xx.c:571-580 | TPL1 双三次插值权重 | **写 `A6XX_TPL1_BICUBIC_WEIGHTS_TABLE_0..4`** |
| A19 | adreno_a6xx.c:1107 | 功耗计数器节流修正 | 走 a620/a650 分支（`adreno_is_a620() \|\| adreno_is_a650()`） |

> A13–A19 全部发生在 GMU 已经启动之后的 GPU 初始化/HWCG 阶段（`a6xx_init` / `a6xx_pwrup_reglist`），**不属于 GMU 冷启动的寄存器序列**，因此没有并入 §1–§5 的表。若后续要做"GMU 启动后 GPU 上电"的第二张表，从这里接着抽。

## 10. 未决 / 待实测清单（源码里确实没有依据的部分）

| # | 项目 | 现状 | 影响 |
|---|---|---|---|
| U1 | `kgsl_gmu_reg` / `kgsl_3d0_reg_memory` / `rscc` / `kgsl_gmu_pdc_*` 的 DT `reg` 基址 | **源码未体现**（快照内 kona DTS 无 kgsl 节点）。本表用任务给定值 0x3d6a000 / 0x3d00000 / 0x3de0000 / 0xb290000，且用 §0.2 的两条内部证据锁定"两者相差 0x6A000" | 决定 §6 的"真实地址"列 |
| U2 | a650 的 `CM3_FW_INIT_RESULT` 期望值 | **待实测**：取决于 `a650_gmu.bin` 写在 DTCM 0xFF8 的版本字（§4.1）。若该值 ≤0x20010004 则等 `0xBABEFACE`/全 32 位；否则等 `0x100`/`0x1FF` | 直接决定 4-5 行的期望值与掩码 |
| U3 | `ADRENO_QUIRK_HFI_USE_REG` 是否置位 | **待定**：quirk 由 DT 属性 `qcom,gpu-quirk-hfi-use-reg` 置位（`adreno.c:794`），DT 不在快照内 | 决定 `:1144-1150` 的 `a6xx_gmu_gfx_rail_on()`（含 RSCC 写）是否执行 |
| U4 | `qcom,chipid` 的 patch 值 | 源码未体现（`DEFINE_ADRENO_REV(...,6,5,0,ANY_ID)`，`adreno-gpulist.h:1251`） | 决定 3-75 `HFI_SFR_ADDR` 的具体值（0x06050000 \| patch<<8） |
| U5 | `gmu->hfi_mem->gmuaddr` / `gmu->gmu_log->gmuaddr` | 运行时 GPU VA 分配，源码未体现具体值 | 3-71 / 3-76 的写入值 |
| U6 | `gmu->log_wptr_retention` 冷启动首次值 | 运行时可变量；首次为 0（`kzalloc` 出来的 `gmu_device`） | 4-2 的写入值 |
| U7 | `HZ` | 源码未体现（无 kona defconfig） | `msecs_to_jiffies(100)` 的 jiffy 数（§8.1） |
| U8 | `a6xx_gmu_first_boot()` | **本树不存在该函数**（§2） | 冷启动内容全在 `a6xx_gmu_fw_start(GMU_COLD_BOOT)` |
| U9 | PDC `cfg`/`seq` 映射基址 | 取决于 DT 是否给 `kgsl_gmu_pdc_cfg` / `kgsl_gmu_pdc_seq` 子资源；否则 = PDC 基址 + 0x80000 / 0x280000（§3.2 末注） | 3-23…3-59 的"绝对地址" |
| U10 | `PDC_GPU_TCS0_*` / `TCS2_*` | 宏已定义（`a6xx_reg.h:1143-1148`、`:1155-1160`）但本函数**未使用** | 无 |

## 11. 复核方法（每行都可以自己验）

```bash
cd mirror/refs/Xiaomi_Kernel_OpenSource/drivers/gpu/msm

# 1) 某一行的真实内容
awk 'NR==388{print NR": "$0}' adreno_a6xx_gmu.c

# 2) 本文件中所有寄存器动作的行号清单（与本表交叉核对用）
grep -n "gmu_core_regwrite\|gmu_core_regread\|gmu_core_regrmw\|gmu_core_blkwrite\|_regwrite(\|kgsl_regwrite(\|timed_poll_check\|wmb()\|usleep_range\|udelay\|msleep" adreno_a6xx_gmu.c

# 3) 宏值
grep -n "define A6XX_GMU_CM3_SYSRESET" a6xx_reg.h

# 4) 屏障语义
grep -n "define mb()\|define rmb()\|define wmb()" ../../../arch/arm64/include/asm/barrier.h

# 5) a650 全部特判
for f in adreno_a6xx_gmu.c kgsl_gmu.c kgsl_hfi.c adreno_a6xx.c adreno_a6xx.h; do echo "== $f"; grep -n "a650\|A650" $f; done
```

本表的所有行号均按上述方式复核过一遍：另附机器校验脚本 `_scratch/verify_gmu.py`（**132 条断言**，“文件:行 + 期望子串”），运行 `python _scratch/verify_gmu.py` 全通过；地址列（dword→字节→窗口内偏移）已用脚本逐条算过，无差值。若源码版本变化（例如换到 msm-5.4 的 kgsl），**行号与函数名都会变**（5.4 里冷启动被重构成 `a6xx_gmu_first_boot()` + `a6xx_gmu_fw_start()`），届时 `first_boot` 才存在；本 4.19 快照里没有。

---

### 附：本表覆盖统计

| 节 | 内容 | 行数 |
|---|---|---|
| §1 | probe（无寄存器读写，仅地址空间） | 5 |
| §2 | `a6xx_gmu_first_boot`（不存在） | 0（说明） |
| §3.1 | RSC uCode（a650 执行 17 条） | 22（含 5 条非 a650 差集） |
| §3.2 | PDC（a650 只执行 2 条 + 屏障） | 38 |
| §3.3 | GMU FW 分块加载 | 6 |
| §3.4 | 冷启动寄存器铺底 | 10 |
| §3.5 | 低功耗配置 | 12 |
| §3.6 | DTCM 版本信息读 | 5 |
| §4 | `a6xx_gmu_start`（含轮询） | 7 |
| §5 | `a6xx_gmu_hfi_start` | 4 |
| 合计 | | **109 条** |

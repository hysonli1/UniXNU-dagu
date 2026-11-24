# 04 — GMU 冷启动寄存器写入：厂商内核二进制 × 源码交叉核对

> 目标：核对「源码里写的 GMU 冷启动寄存器写入」在**实际编译产物**（`hw-dump/fw-os2/kernel-Image`）里是否一致，重点防
> config / 宏 / 内联裁掉、以及编译器重排。
> 只读分析：未改动仓库源码、未编译、未刷机。
>
> 结论先行：**四步顺序与全部寄存器数值在二进制里逐条对上，没有缺失、没有重排**；
> 但 `a6xx_gmu_start` / `a6xx_gmu_fw_start` / `a6xx_gmu_hfi_start` / `a6xx_gmu_power_config` /
> `load_gmu_version_info` / `load_gmu_fw` / `timed_poll_check` **都没有独立符号**——它们被 clang 内联进
> `a6xx_gmu_rpmh_gpu_pwrctrl` 一个 0x19f0 字节的大函数里（`CONFIG_KALLSYMS_ALL=y` 也查不到，是内联而非被裁）。
> 因此本报告的"函数体"均指该内联副本的字节范围，逐条给出地址+编码字。

> **更正（lead 复核，2026-11-24）**：下文与本 kit 对比得出的“4 处差异”**不成立**，不要拿它当结论：
> 1. 被内联的这个函数是 `a6xx_gmu_rpmh_gpu_pwrctrl()`（`adreno_a6xx_gmu.c:1353-1386`）的 switch，**里面同时含 GMU_SUSPEND / GMU_FW_STOP 两条路径**。`SYSRESET=1` 出自 `a6xx_gmu_suspend`(:1249) 与 `a6xx_rpmh_power_off_gpu`(:492)，**不是冷启动路径**；冷启动只写 0。
> 2. `FALNEXT` 在整个厂商源码里**零命中**（全树只有 `A6XX_GPU_GMU_CX_GMU_CX_FAL_INTF`，:1060，且被 `if (a6xx_core->veto_fal10)` 包着）——“多写 FALNEXT”是反汇编误读。
> 3. `GBIF_HALT` 是 `if (adreno_has_gbif())` 条件写（:380-381）；a650 `has_gbif=true`，所以二进制里是一条条件跳转后的 store，**不是缺失**。
> 真正可用的结论只有：四步顺序、全部立即数、`wmb()=dsb st`、GMU/GPU 两个 ioremap 与 `gmu2gpu_offset=0x1A800` —— 这些与源码逐条一致。
---

## 0. 取数口径（可复现）

| 项 | 值 |
|---|---|
| 镜像 | `hw-dump/fw-os2/kernel-Image`，54,849,552 B，裸 AArch64 Image（无 ELF 头） |
| 链接基址 | `K = 0xffffff8008080000`（file offset 0 ↔ 该 VA；`_head`/`_text` 符号自证） |
| 版本串 | `Linux version 4.19.157-perf-gb57830672689 ... clang version 10.0.7 ... #1 SMP PREEMPT Tue Jul 1 02:45:57 UTC 2025` |
| 关键 config | `CONFIG_KALLSYMS=y`、`CONFIG_KALLSYMS_ALL=y`、`CONFIG_LTO_NONE=y`、`CONFIG_HZ=250`、`CONFIG_QCOM_KGSL=y`（`CONFIG_DRM_MSM` 未设） |
| 符号表 | `hw-dump/fw-os2/kallsyms.txt`，135,801 行；格式为 `<16 位 hex VA><空格><name>`，按 VA 升序，首行 `ffffff8008080000 _head`；含本地符号（`.cold`/`._rs` 都在），所以"查不到"= 真没有符号 |
| 反汇编 | NDK 27 `llvm-objdump.exe -d --triple=aarch64-linux-gnu`，对象为既有切片 `hw-dump/fw-os2/kgmu-320k.elf`（`0xffffff80087a0000..0xffffff80087f0000`，由 `tools/mk_kernel_slice.py` 生成），共 80,906 行 |
| 数据流核对 | 自写 `_scratch/gmubin/gmutrace.py`（本报告的一次性工具，未入库）：识别 `mov/movz/movk/movn`、`add/sub #imm`、`adrp+ldr` 字面池、`ldr` 结构偏移、`csel/csinv`，在每次 `bl gmu_core_reg{write,read,rmw}` 处还原 `w1=offsetwords / w2=value`，并回带产生该常量的指令编码 |
| 符号注释 | 自写 `_scratch/gmubin/annot.py`：给 `bl/b.cond/adrp` 加符号注释 |

> 指令字节一律写成 **编码字（32-bit，按 llvm-objdump 打印的大端书写）**；内存中为小端。地址是链接期虚拟地址，
> 换算文件偏移 `off = VA - K`。

---

## 1. 符号定位（必须做）

| 目标符号 | kallsyms 结果 | 说明 |
|---|---|---|
| `a6xx_gmu_start` | **未取得** | 内联进 `a6xx_gmu_rpmh_gpu_pwrctrl`（`0xffffff80087d9d68`）；内联副本语义段 `0xffffff80087da530`–`0xffffff80087dad30`（见 §2） |
| `a6xx_gmu_fw_start` | **未取得** | 同上；冷启动分支入口 `0xffffff80087d9dc4`，主体 `0xffffff80087d9df8`–`0xffffff80087da3ac`，尾部 `0xffffff80087da2fc`–（见 §3） |
| `a6xx_gmu_hfi_start` | **未取得** | 同上；内联副本 `0xffffff80087dae74`–`0xffffff80087daf30`（见 §4.3） |
| `a6xx_gmu_power_config` | **未取得** | 同上；内联副本 `0xffffff80087da3b4`–`0xffffff80087da4d0`（见 §4.1） |
| `a6xx_rpmh_power_on_gpu` | `0xffffff80087dc5f8` | **独立函数**，下一符号 `0xffffff80087dc858`，长 `0x260` B（见 §4.5） |
| `load_gmu_version_info` | **未取得** | 内联副本 `0xffffff80087da4d4`–`0xffffff80087da52c`（见 §4.2） |
| `a6xx_gmu_fw_load` | **未取得** | 厂商 4.19 源码里**没有**这个名字；等价物是 `static int load_gmu_fw()`（`adreno_a6xx_gmu.c:540`），同样被内联；其 TCM 装载在 `0xffffff80087da624` 与 `0xffffff80087db384` 两处 `bl gmu_core_blkwrite`（见 §4.4） |
| `timed_poll_check` | **未取得** | 全内联；本函数内可见 4 个独立轮询循环（`0xffffff80087dacc4`、`0xffffff80087daec4`、`0xffffff80087da664`、`0xffffff80087d9f70`），形制一致（见 §2.4） |

**"未取得 ≠ 被裁"** 的证据：

1. `CONFIG_KALLSYMS_ALL=y`，静态函数本应全部有符号；同一编译单元里
   `a6xx_gmu_load_firmware`(`0xffffff80087d9820`)、`a6xx_gmu_oob_set`(`0xffffff80087d9938`)、
   `a6xx_gmu_sptprac_enable`(`0xffffff80087d93f0`)、`a6xx_gmu_hfi_start_msg`(`0xffffff80087d9d08`)
   都有符号——说明这 6 个不是被 strip 掉。
2. `a6xx_gmu_rpmh_gpu_pwrctrl` 独占 `0xffffff80087d9d68..0xffffff80087db758`（`0x19f0` B）；
   源码里该函数只有 30 行（`adreno_a6xx_gmu.c:1347-1379`，仅一个 `switch` 分发）。0x19f0 字节说明
   `GMU_FW_START`/`GMU_SUSPEND`/`GMU_FW_STOP`/`GMU_DCVS_NOHFI`/`GMU_NOTIFY_SLUMBER` 五个 case 的被调函数
   全部内联进来了（内联阈值够大，clang 10 -O2 的常规行为）。
3. 反汇编里能逐条认出源码语句（下文的偏移/立即数完全对得上），不存在"整段被优化掉"。

配套地址（本报告反复引用）：

| 名字 | 地址 | 用途 |
|---|---|---|
| `gmu_core_regwrite` | `0xffffff80087a7138` | GMU 块写（真正 `str` 在 `0x87a7244`） |
| `gmu_core_regread` | `0xffffff80087a70d0` | GMU 块读（真正 `ldr` 在 `0x87a7120`） |
| `gmu_core_regrmw` | `0xffffff80087a72d0` | 读改写 |
| `gmu_core_blkwrite` | `0xffffff80087a7268` | TCM 批量写（`__memcpy_toio`） |
| `adreno_regwrite` | `0xffffff80087e3f98` | GPU 块写（`ftbl->regwrite` 实现，真正 `str` 在 `0x87e4080`） |
| `usleep_range` | `0xffffff8009534440` | 轮询睡眠 |
| `jiffies_64` | `0xffffff800b206980` | 轮询超时源 |

---

## 2. `a6xx_gmu_start`（内联副本，`0xffffff80087da530`–`0xffffff80087dad30`）

源码：`mirror/refs/Xiaomi_Kernel_OpenSource/drivers/gpu/msm/adreno_a6xx_gmu.c:363-406`。

### 2.1 函数头：val / mask 的选择（`0x87da530`–`0x87da564`）

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087da530` | `f941b27a` | `ldr x26,[x19,#0x360]` | `x26 = KGSL_GMU_DEVICE(device)`（即 `device->gmu_core.ptr`；供 `gmu->ver.core`、`gmu->log_wptr_retention` 用） |
| `0xffffff80087da534` | `52803feb` | `mov w11,#0x1ff` | mask 候选 0x1FF |
| `0xffffff80087da538` | `f948ca68` | `ldr x8,[x19,#0x1190]` | 芯片 core 结构（`[x8]` 后文当 GPU id 比较，`[x8+0x7c]` 当 `veto_fal10`） |
| `0xffffff80087da53c` | `5280200c` | `mov w12,#0x100` | val 候选 0x100 |
| `0xffffff80087da540` | `b9400349` | `ldr w9,[x26]` | `w9 = gmu->ver.core` |
| `0xffffff80087da544` | `b940010a` | `ldr w10,[x8]` | `w10 = gpu_id`（A650 = 0x28a，见 §3.1 的 0x28a 比较） |
| `0xffffff80087da548` | `528000a8` | `mov w8,#0x5` | |
| `0xffffff80087da54c` | `72a40028` | `movk w8,#0x2001,lsl#16` | `w8 = 0x20010005` |
| `0xffffff80087da550` | `6b08013f` | `cmp w9,w8` | 源码 `if (gmu->ver.core <= 0x20010004)` → 编译器改写为 `>= 0x20010005` 判定 |
| `0xffffff80087da554` | `529f59c8` | `mov w8,#0xface` | |
| `0xffffff80087da558` | `72b757c8` | `movk w8,#0xbabe,lsl#16` | `w8 = 0xBABEFACE` |
| `0xffffff80087da55c` | `51096149` | `sub w9,w10,#0x258` | **`adreno_has_gbif()` 内联**：`a6xx` 族判定（600=0x258 起） |
| `0xffffff80087da560` | `5a9f217b` | `csinv w27,w11,wzr,hs` | **`w27 = mask`**：`ver.core >= 0x20010005 ? 0x1FF : 0xFFFFFFFF` |
| `0xffffff80087da564` | `1a8c311c` | `csel w28,w8,w12,lo` | **`w28 = val`**：`ver.core < 0x20010005 ? 0xBABEFACE : 0x100` |

与源码逐字一致：0x1FF / 0xFFFFFFFF / 0x100 / 0xBABEFACE / 0x20010004 的边界全部还原。

### 2.2 第 1 步：GBIF_HALT = 0（`0x87da568`–`0x87da5b0`，双路径）

`adreno_has_gbif()` 的内联判定（源码 `adreno.h:1800`：`a6xx && !a630`）：

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087da568` | `7101913f` | `cmp w9,#0x64` | `gpu_id-0x258 < 0x64`（即 600..699） |
| `0xffffff80087da56c` | `1a9f27e8` | `cset w8,lo` | |
| `0xffffff80087da570` | `710af95f` | `cmp w10,#0x2be` | `gpu_id == 0x2BE` 额外纳入 |
| `0xffffff80087da574` | `1a9f17e9` | `cset w9,eq` | |
| `0xffffff80087da578` | `7109d95f` | `cmp w10,#0x276` | **0x276 = 630 → 无 GBIF**（与 `adreno_is_a630()` 对应） |
| `0xffffff80087da57c` | `54003940` | `b.eq 0x87daca4` | 跳过 GBIF，直接去 CP_RESP |
| `0xffffff80087da580` | `2a080128` | `orr w8,w9,w8` | |
| `0xffffff80087da584` | `34003908` | `cbz w8,0x87daca4` | 两个判据都不成立 → 跳过 GBIF |
| `0xffffff80087da588` | `b9402a68` | `ldr w8,[x19,#0x28]` | **`device->reg_len`**（`kgsl_regwrite` 越界检查内联） |
| `0xffffff80087da58c` | `529e22a9` | `mov w9,#0xf115` | `4*0x3C45+1`：`kgsl_is_register_offset(device,0x3C45)` 的边界 |
| `0xffffff80087da590` | `6b09011f` | `cmp w8,w9` | |
| `0xffffff80087da594` | `54001ea3` | `b.lo 0x87da968` | 越界 → 走 `gmu_core_is_register_offset` 兜底分支 |

正常路径（GPU 块，经 `device->ftbl->regwrite = adreno_regwrite`）：

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087da598` | `f941ee68` | `ldr x8,[x19,#0x3d8]` | `x8 = device->ftbl` |
| `0xffffff80087da59c` | `528788a1` | `mov w1,#0x3c45` | **A6XX_GBIF_HALT = 0x3C45**（GPU 块 dword） |
| `0xffffff80087da5a0` | `aa1303e0` | `mov x0,x19` | device |
| `0xffffff80087da5a4` | `2a1f03e2` | `mov w2,wzr` | **value = 0** |
| `0xffffff80087da5a8` | `f9400508` | `ldr x8,[x8,#0x8]` | `ftbl->regwrite`（表项 +0x8） |
| `0xffffff80087da5ac` | `d63f0100` | `blr x8` | 间接调用 `adreno_regwrite` |
| `0xffffff80087da5b0` | `140001bd` | `b 0x87daca4` | 第 1 步完成，转第 2 步 |

兜底路径（`0x87da968`，`reg_len` 不足时；语义仍是 `kgsl_regwrite` 的第二个分支）：

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087da968` | `528788a1` | `mov w1,#0x3c45` | |
| `0xffffff80087da970` | `97ff31ca` | `bl gmu_core_is_register_offset` | |
| `0xffffff80087da978` | `360018e0` | `tbz w0,#0,0x87dac94` | 不在 GMU 窗口 → `WARN` + `brk #0x800`（`0x87dac94`–`0x87daca0`） |
| `0xffffff80087da984` | `97ff31ed` | `bl gmu_core_regwrite` | 在 GMU 窗口则走 GMU 映射写同一 offset |
| `0xffffff80087da988` | `140000c7` | `b 0x87daca4` | |

> 注意：**GBIF_HALT 走的是 GPU 块映射**（`device->ftbl->regwrite` → `adreno_regwrite` → `str w20,[x8]`，
> `x8 = device->reg_virt + offset*4`），不是 GMU 块映射。两者基址不同，见 §5。

### 2.3 第 2/3 步：PWR_COL_CP_RESP ← log_wptr_retention，CM3_SYSRESET ← 0

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087daca4` | `b94b6b42` | `ldr w2,[x26,#0xb68]` | **`w2 = gmu->log_wptr_retention`**（运行期值，不是常量！） |
| `0xffffff80087daca8` | `51024f01` | `sub w1,w24,#0x93` | `w24=0x1F994`（`0x87d9dc8/0x87d9dd0` 求得）→ **0x1F901 = A6XX_GPU_GMU_CX_GMU_PWR_COL_CP_RESP** |
| `0xffffff80087dacac` | `aa1303e0` | `mov x0,x19` | |
| `0xffffff80087dacb0` | `97ff3122` | `bl gmu_core_regwrite` | **写 0x1F901 = log_wptr_retention** |
| `0xffffff80087dacb4` | `aa1303e0` | `mov x0,x19` | |
| `0xffffff80087dacb8` | `321517e1` | `mov w1,#0x1f800` | **A6XX_GMU_CM3_SYSRESET = 0x1F800** |
| `0xffffff80087dacbc` | `2a1f03e2` | `mov w2,wzr` | **value = 0**（只有"释放复位"，没有先写 1 的断言） |
| `0xffffff80087dacc0` | `97ff311e` | `bl gmu_core_regwrite` | **写 0x1F800 = 0** |

### 2.4 第 4 步：轮询 CM3_FW_INIT_RESULT（`0x87dacc4`–`0x87dad30`）

```
0x87dacc4  90015179   adrp  x25, 0xffffff800b206000
0x87dacc8  d5033e9f   dsb   st                 ; wmb()  →  dsb st（不是 dmb）
0x87daccc  52800157   mov   w23, #0xa          ; usleep_range(10, 100)
0x87dacd0  52800c98   mov   w24, #0x64
0x87dacd4  f944c328   ldr   x8, [x25, #0x980]  ; jiffies_64  @0xffffff800b206980
0x87dacd8  91006514   add   x20, x8, #0x19     ; deadline = jiffies + 25 ticks (HZ=250 → 100 ms)
0x87dacdc  910063e2   add   x2, sp, #0x18      ; &val
0x87dace0  aa1303e0   mov   x0, x19
0x87dace4  2a1503e1   mov   w1, w21            ; w21 = 0x1F81C  (0x87da2fc 处 sub w21,w24,#0x178)
0x87dace8  97ff30fa   bl    gmu_core_regread    ; read 0x1F81C = A6XX_GMU_CM3_FW_INIT_RESULT
0x87dacec  b9401be8   ldr   w8, [sp, #0x18]
0x87dacf0  0a1b0108   and   w8, w8, w27         ; mask = w27（0x1FF 或 0xFFFFFFFF）
0x87dacf4  6b1c011f   cmp   w8, w28             ; 期望 = w28（0x100 或 0xBABEFACE）
0x87dacf8  540001e0   b.eq  0x87dad34           ; 命中 → 退出
0x87dacfc  aa1703e0   mov   x0, x23             ; 10
0x87dad00  aa1803e1   mov   x1, x24             ; 100
0x87dad04  943565cf   bl    usleep_range
0x87dad08  f944c328   ldr   x8, [x25, #0x980]   ; 重新读 jiffies
0x87dad0c  eb08029f   cmp   x20, x8
0x87dad10  54fffe65   b.pl  0x87dacdc           ; 未到期 → 再读
0x87dad14  910063e2   add   x2, sp, #0x18       ; 到期后再给一次机会（源码 timed_poll_check 的收尾读）
0x87dad18  aa1303e0   mov   x0, x19
0x87dad1c  2a1503e1   mov   w1, w21
0x87dad20  97ff30ec   bl    gmu_core_regread
0x87dad24  b9401be8   ldr   w8, [sp, #0x18]
0x87dad28  0a1b0108   and   w8, w8, w27
0x87dad2c  6b1c011f   cmp   w8, w28
0x87dad30  54001021   b.ne  0x87daf34           ; 仍不命中 → 失败路径
```

失败路径（源码 `dev_err(... "GMU doesn't boot: 0x%x")` + 读 DTCM breadcrumb）：

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087daf34` | `111ffec1` | `add w1,w22,#0x7ff` | `w22=0x1CBF8` → **0x1D3F7 = A6XX_GMU_CM3_DTCM_START + (0x3fdc>>2)**，与源码一致 |
| `0xffffff80087daf40` | `97ff3064` | `bl gmu_core_regread` | 读 breadcrumb |
| `0xffffff80087daf58` | `94005e88` | `bl _dev_err` | 字符串 `0xffffff800a8fa9a0` = `"GMU doesn't boot: 0x%x\n"`（镜像内实测） |
| `0xffffff80087daf5c` | `12800db5` | `mov w21,#-0x6e` | **-110 = -ETIMEDOUT** |

### 2.5 四步顺序结论：**一致**

```
0x87da59c/0x87da5ac  GBIF_HALT (0x3C45, GPU 块) = 0
        │  b 0x87daca4（非 a6xx / a630 在 0x87da57c/0x87da584 直接跳到这里，跳过 GBIF）
        ▼
0x87dacb0            PWR_COL_CP_RESP (0x1F901) = gmu->log_wptr_retention
        ▼
0x87dacc0            CM3_SYSRESET (0x1F800) = 0
        ▼
0x87dacc8            dsb st
        ▼
0x87dace8 …          poll CM3_FW_INIT_RESULT (0x1F81C) & mask == val
```

- 四步**按源码顺序**出现，中间没有插入其它 GMU 写。
- 编译器没有把 `wmb()` 弱化成 `dmb`，也没有删除（`0x87dacc8: d5033e9f  dsb st`）。
- **没有一个 `str/strb` 直接写 GMU 寄存器**：全部通过 `bl gmu_core_regwrite`。真正的 MMIO store 只存在于
  `gmu_core_regwrite` 内部（`0x87a7244: b9000113  str w19,[x8]`，见 §5）。因此"偏移与立即数"体现在 `w1/w2`
  的常量/表达式上，而不是内联的 `str [xN,#imm]`。

---

## 3. `a6xx_gmu_fw_start` 冷启动分支（内联副本）

源码：`adreno_a6xx_gmu.c:1048-1165`。该函数被内联进 `a6xx_gmu_rpmh_gpu_pwrctrl` 的 `case GMU_FW_START`。

### 3.1 分发与 boot_state 判定

`a6xx_gmu_rpmh_gpu_pwrctrl(device, mode, arg1, arg2)`：`w1=mode`、`w2=arg1`、`w3=arg2`。

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087d9d8c` | `2a0203f5` | `mov w21,w2` | `w21 = arg1 = boot_state` |
| `0xffffff80087d9d90` | `2a0103e2` | `mov w2,w1` | `w2 = mode` |
| `0xffffff80087d9d98` | `7100103f` | `cmp w1,#4` | mode 0..4 |
| `0xffffff80087d9db0` | `910de129` | `add x9,x9,#0x378` | 跳表 VA `0xffffff80099d3378` |
| `0xffffff80087d9db4` | `1000008a` | `adr x10,0x87d9dc4` | 表基址 |
| `0xffffff80087d9db8` | `3868692b` | `ldrb w11,[x9,x8]` | 取字节 |
| `0xffffff80087d9dbc` | `8b0b094a` | `add x10,x10,x11,lsl#2` | ×4 |
| `0xffffff80087d9dc0` | `d61f0140` | `br x10` | 间接跳转 |

镜像内跳表实测（file offset `0x1953378`，8 字节）：

| idx | 字节 | 目标 | 对应枚举（`kgsl_gmu_core.h:71-75`） |
|---|---|---|---|
| 0 | `0x00` | `0xffffff80087d9dc4` | `GMU_FW_START`（本报告 §3） |
| 1 | `0x2d` | `0xffffff80087d9e78` | `GMU_FW_STOP` |
| 2 | `0x66` | `0xffffff80087d9f5c` | `GMU_SUSPEND` |
| 3 | `0x8b` | `0xffffff80087d9ff0` | `GMU_DCVS_NOHFI` |
| 4 | `0xdb` | `0xffffff80087da130` | `GMU_NOTIFY_SLUMBER` |

冷/暖判定：`GMU_WARM_BOOT=0`、`GMU_COLD_BOOT=1`（`kgsl_gmu_core.h:32-33`）。

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087d9dec` | `34002815` | `cbz w21,0x87da2ec` | `boot_state==0`（WARM）→ 只调 `a6xx_rpmh_power_on_gpu` 后并入尾段 |
| `0xffffff80087d9df4` | `54002841` | `b.ne 0x87da2fc` | 其它值 → 直接到尾段（源码 `default: break;`） |
| `0xffffff80087d9df8` | `1100e301` | `add w1,w24,#0x38` | 只有 `boot_state==1` 落到这里：`0x1F994+0x38 = 0x1F9CC` |

### 3.2 FAL_INTF（0x1F8F0）= 1 —— **有条件的**

源码在 `switch` 之前：`if (a6xx_core->veto_fal10) gmu_core_regwrite(device, A6XX_GPU_GMU_CX_GMU_CX_FAL_INTF, 1);`

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087d9dc4` | `f948ca68` | `ldr x8,[x19,#0x1190]` | 取 chip core 结构 |
| `0xffffff80087d9dc8` | `529f3298` | `mov w24,#0xf994` | 常量基址开始构造 |
| `0xffffff80087d9dd0` | `72a00038` | `movk w24,#0x1,lsl#16` | **`w24 = 0x1F994`**（后续所有 GMU offset 以它为基） |
| `0xffffff80087d9dd4` | `3941f108` | `ldrb w8,[x8,#0x7c]` | `a6xx_core->veto_fal10` |
| `0xffffff80087d9dd8` | `340000a8` | `cbz w8,0x87d9dec` | **为 0 则整条写被跳过** |
| `0xffffff80087d9ddc` | `51029301` | `sub w1,w24,#0xa4` | **0x1F8F0 = A6XX_GPU_GMU_CX_GMU_CX_FAL_INTF** |
| `0xffffff80087d9de4` | `52800022` | `mov w2,#0x1` | **value = 1** |
| `0xffffff80087d9de8` | `97ff34d4` | `bl gmu_core_regwrite` | 写 FAL_INTF |

> `A6XX_GPU_GMU_CX_GMU_CX_FALNEXT_INTF`（0x1F8F1）在**整个镜像里一次也没写**（对 `0x1f8f1` 全文件检索为 0 次）；
> 厂商源码也只写 `FAL_INTF`。

### 3.3 GENERAL_7（0x1F9CC）= 1，然后 RPMh/RSC 与 FW 装载

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087d9df8` | `1100e301` | `add w1,w24,#0x38` | **0x1F9CC = A6XX_GMU_GENERAL_7** |
| `0xffffff80087d9e00` | `52800022` | `mov w2,#0x1` | **value = 1**（"Turn on TCM retention"） |
| `0xffffff80087d9e04` | `97ff34cd` | `bl gmu_core_regwrite` | 写 GENERAL_7 |
| `0xffffff80087d9e08` | `f941c668` | `ldr x8,[x19,#0x388]` | `device->gmu_core.flags` |
| `0xffffff80087d9e0c`–`0x87d9e30` | `c85f7d09`/`c80bfd0a`/`d5033bbf` | `ldxr`/`stlxr`/`dmb ish` | `test_and_set_bit(GMU_BOOT_INIT_DONE, ...)` 原子置位 |
| `0xffffff80087d9e34` | `37003c09` | `tbnz w9,#0,0x87da5b4` | 已初始化 → 走 `a6xx_rpmh_power_on_gpu`（`0x87dc5f8`） |
| `0xffffff80087da5b8` | `94000810` | `bl a6xx_rpmh_power_on_gpu` | 源码 `ret = a6xx_rpmh_power_on_gpu(device)` |
| `0xffffff80087da5c4` | `b948ab62` | `ldr w2,[x27,#0x8a8]` | `gmu->load_mode`（`x27 = device->gmu`，`0x87d9dcc` 装载） |
| `0xffffff80087da5c8` | `7100085f` | `cmp w2,#2` | 必须 `TCM_BOOT`（enum 第 3 项 = 2，`kgsl_gmu.h:133-138`） |
| `0xffffff80087da5cc` | `54004cc1` | `b.ne 0x87daf64` | 不是 TCM_BOOT → 错误分支 `"Unsupported GMU load mode"`（字符串 `0xffffff800a8fa7e8` = `"Unsupported GMU load mode %d\n"`，镜像实测） |
| `0xffffff80087da624` | `97ff3311` | `bl gmu_core_blkwrite` | **`load_gmu_fw` 的 ITCM 块装载**（offsetwords `w1=0x1B400` = `A6XX_GMU_CM3_ITCM_START`） |
| `0xffffff80087da628` | `d5033e9f` | `dsb st` | 源码 `wmb()`（"Proceed only after the FW is written"） |
| `0xffffff80087da62c` | `17ffff34` | `b 0x87da2fc` | 进入 `fw_start` 的寄存器尾段 |

> 另一条 `load_gmu_fw` 的 DTCM 分支在 `0xffffff80087db384`（同样 `bl gmu_core_blkwrite`），即源码里的
> `md->mem_type == GMU_DTCM` 分支；两处都是 `__memcpy_toio` 进 TCM 窗口，不经过 `gmu_core_regwrite`。
>
> `_load_gmu_rpmh_ucode()`（`RSC` 微码 + `PDC` 配置）在 `0x87d9e50` 后内联展开，`0x87daf7c`–`0x87db0b8` 可见
> 对 ioremap 后 RSC 窗口的直接 `str`（`0x87db050: b900012a  str w10,[x9]`，写 `0xEAAAE5A0` 等 5 个 sequencer 字），
> 与源码 `a6xx_load_rsc_ucode()` 的 5 个字面值一致。

### 3.4 尾段寄存器写入（源码 1112–1135 行）：逐条对照

尾段入口 `0x87da2fc`（WARM 分支 `0x87da2f0` 调完 `a6xx_rpmh_power_on_gpu` 后也并到这里）。
所有 offset 由 `w24 = 0x1F994` 加减得到，value 由 `sub`/`add` 之外的指令构造。

| # | 源码 | 寄存器（源码宏） | offsetwords | 二进制站点 / 取值指令 | 结果 |
|---|---|---|---|---|---|
| 1 | `:1113` | `A6XX_GMU_CM3_FW_INIT_RESULT` | **0x1F81C** | `0x87da2fc: 5105e315  sub w21,w24,#0x178` → `0x87da308: 2a1f03e2  mov w2,wzr` → `0x87da30c: 97ff338b  bl regwrite` | **0** |
| 2 | `:1114` | `A6XX_GMU_CM3_BOOT_CONFIG` | **0x1F801** | `0x87da310: b948ab62  ldr w2,[x27,#0x8a8]`（`gmu->load_mode`）→ `0x87da314: 51064f01  sub w1,w24,#0x193` → `0x87da31c: bl regwrite` | **2**（静态：`kgsl_gmu.c:1312` 无条件 `gmu->load_mode = TCM_BOOT`(2)；且上文 `0x87da5c8` 已 `cmp w2,#2` 卡死该值） |
| 3 | `:1116` | `A6XX_GMU_HFI_QTBL_ADDR` | **0x1F985** | `0x87da320: f9401f68  ldr x8,[x27,#0x38]`（`gmu->hfi_mem`）→ `0x87da324: 51003f01  sub w1,w24,#0xf` → `0x87da32c: b9400902  ldr w2,[x8,#0x8]`（`gmuaddr`）→ `0x87da330: bl regwrite` | `hfi_mem->gmuaddr`（运行期） |
| 4 | `:1117` | `A6XX_GMU_HFI_QTBL_INFO` | **0x1F984** | `0x87da334: 51004301  sub w1,w24,#0x10` → `0x87da33c: 52800022  mov w2,#0x1` → `0x87da340: bl regwrite` | **1** |
| 5 | `:1119` | `A6XX_GMU_AHB_FENCE_RANGE_0` | **0x23B11** | `0x87da344: 52868088  mov w8,#0x3404` / `0x87da34c: 72a00048  movk w8,#0x2`（=`0x23404`）/ `0x87da354: 111c3501  add w1,w8,#0x70d`；`0x87da348: 52811402  mov w2,#0x8a0` / `0x87da350: 72b01402  movk w2,#0x80a0,lsl#16` → `0x87da35c: bl regwrite` | **0x80A008A0** ✅ 与 `GMU_FENCE_RANGE_MASK` 一致 |
| 6 | `:1126` | `A6XX_GMU_CM3_CFG` | **0x1F82D** | `0x87da360: 51059f01  sub w1,w24,#0x167` → `0x87da364: 52880a42  mov w2,#0x4052` → `0x87da36c: bl regwrite` | **0x4052** |
| 7 | `:1145` | `A6XX_GMU_HFI_SFR_ADDR` | **0x1F982** | `0x87da370: b9512a68  ldr w8,[x19,#0x1128]`（chipid）→ `0x87da374: 51004b01  sub w1,w24,#0x12` → chipid 压缩：`0x87da37c lsl w10,w8,#4` / `0x87da380 and w9,w8,#0xffff0000` / `0x87da384 and w10,w10,#0xff000` / `0x87da388 ubfiz w8,w8,#8,#8` / `0x87da38c-390 orr` → `0x87da394: bl regwrite` | `(chipid&0xFFFF0000) OR (minor<<12) OR (patch<<8)` |
| 8 | `:1151` | `A6XX_GPU_GMU_CX_GMU_PWR_COL_CP_MSG` | **0x1F900** | `0x87da398: f9402768  ldr x8,[x27,#0x48]`（`gmu->gmu_log`）→ `0x87da39c: 51025301  sub w1,w24,#0x94` → `0x87da3a8: 12144d02  and w2,w8,#0xfffff000` → `0x87da3ac: bl regwrite` | `gmuaddr & 0xFFFFF000`（size 字段 = 0，常量折叠，见下） |

说明：第 8 项源码是 `(gmuaddr & 0xFFFFF000) | ((LOGMEM_SIZE/SZ_4K - 1) & 0xFF)`，而
`LOGMEM_SIZE = SZ_4K`（`kgsl_gmu.h:77`）→ 低 8 位恒为 `(1-1)&0xFF = 0`，被编译器常量折叠掉。
所以二进制里只有 `0x87da3a8: 12144d02  and w2,w8,#0xfffff000`、没有 `orr`——**这是等价，不是缺失**；
若有人把 LOGMEM_SIZE 改大，这段才会出现额外的 `orr #(n-1)`。

### 3.5 `a6xx_gmu_power_config()`（内联，`0x87da3b4`–`0x87da4d0`）

源码 `:311-357`。

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087da3b4` | `51161701` | `sub w1,w24,#0x585` | **0x1F40F = A6XX_GMU_SYS_BUS_CONFIG** |
| `0xffffff80087da3bc` | `52800022` | `mov w2,#0x1` | 1 |
| `0xffffff80087da3c0` | `97ff335e` | `bl gmu_core_regwrite` | |
| `0xffffff80087da3c4` | `51165301` | `sub w1,w24,#0x594` | **0x1F400 = A6XX_GMU_ICACHE_CONFIG**，值 1（`0x87da3cc: 52800022`） |
| `0xffffff80087da3d4` | `51164f01` | `sub w1,w24,#0x593` | **0x1F401 = A6XX_GMU_DCACHE_CONFIG**，值 1 |
| `0xffffff80087da3e4` | `51035316` | `sub w22,w24,#0xd4` | **0x1F8C0 = A6XX_GMU_PWR_COL_INTER_FRAME_CTRL** |
| `0xffffff80087da3e8` | `52808002` | `mov w2,#0x400` | |
| `0xffffff80087da3ec` | `72a13882` | `movk w2,#0x9c4,lsl#16` | **0x09C40400** |
| `0xffffff80087da3f8` | `97ff3350` | `bl gmu_core_regwrite` | |
| `0xffffff80087da3fc` | `b948ba88` | `ldr w8,[x20,#0x8b8]` | `gmu->idle_level` |
| `0xffffff80087da400` | `51000908` | `sub w8,w8,#0x2` | switch 归一化（`GPU_HW_NAP`=2 起） |
| `0xffffff80087da404` | `71000d1f` | `cmp w8,#3` | |
| `0xffffff80087da408` | `54000548` | `b.hi 0x87da4b0` | 高于 IFPC → 跳过 IFPC/NAP/MIN_VOLT 分支 |
| `0xffffff80087da42c` | `5102b301` | `sub w1,w24,#0xac` | **0x1F8E8 = A6XX_GMU_RPMH_CTRL** |
| `0xffffff80087da434` | `2a1f03e2` | `mov w2,wzr` | mask = 0（`gmu_core_regrmw`，等价 OR） |
| `0xffffff80087da438` | `52820003` | `mov w3,#0x1000` | `RPMH_ENABLE_MASK = 0x1000` |
| `0xffffff80087da43c` | `97ff33a5` | `bl gmu_core_regrmw` | **`RPMH_CTRL` OR `0x1000`** |
| `0xffffff80087da440` | `5102af01` | `sub w1,w24,#0xab` | `0x1F8E9 = A6XX_GMU_RPMH_HYST_CTRL`，`w3=0xFA0`（`MIN_BW_HYST`），仅 `GPU_HW_MIN_VOLT` 分支 |
| `0xffffff80087da454` | `5102c301` | `sub w1,w24,#0xb0` | `0x1F8E4 = A6XX_GMU_GPU_NAP_CTRL`，`HW_NAP_ENABLE_MASK`，仅 `≤GPU_HW_NAP` 路径 |

kit 的 phase 5 注释写明按 `idle level ACTIVE`（“no IFPC, no SPTP collapse”，`A650Gmu.c:246`），因此运行期只走
`0x1F40F/0x1F400/0x1F401/0x1F8C0` 四个写 + 末尾 `0x1F8E8 |= 0x1000`。**四个写与最后一个 rmw 的相对顺序与源码一致。**

### 3.6 `load_gmu_version_info()`（内联，`0x87da4d4`–`0x87da52c`）

源码 `:1026-1042`。

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087da4d4` | `f941b277` | `ldr x23,[x19,#0x360]` | `x23 = device->gmu` |
| `0xffffff80087da4d8` | `52997f16` | `mov w22,#0xcbf8` | |
| `0xffffff80087da4dc` | `72a00036` | `movk w22,#0x1,lsl#16` | `w22 = 0x1CBF8`（= `DTCM_START(0x1C400)+0x7F8`） |
| `0xffffff80087da4e4` | `112002c1` | `add w1,w22,#0x800` | **0x1D3F8 = CM3_DTCM_START+0xFF8** → `gmu->ver.core` |
| `0xffffff80087da4e8` | `aa1703e2` | `mov x2,x23` | 输出到 `gmu->ver.core` |
| `0xffffff80087da4ec` | `97ff32f9` | `bl gmu_core_regread` | |
| `0xffffff80087da4f4` | `112006c1` | `add w1,w22,#0x801` | +0xFF9 → `ver.core_dev`（`[x23,#4]`） |
| `0xffffff80087da504` | `11200ac1` | `add w1,w22,#0x802` | +0xFFA → `ver.pwr`（`[x23,#8]`） |
| `0xffffff80087da514` | `11200ec1` | `add w1,w22,#0x803` | +0xFFB → `ver.pwr_dev`（`[x23,#0xC]`） |
| `0xffffff80087da524` | `112012c1` | `add w1,w22,#0x804` | +0xFFC → `ver.hfi`（`[x23,#0x10]`） |

5 次读、5 个连续偏移、5 个连续输出字段，与源码逐条一致（`source:1034-1041`）。

---

## 4. 其余函数

### 4.1 `a6xx_gmu_hfi_start()`（内联，`0x87dae74`–`0x87daf30`）

源码 `:414-429`。

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087dae74` | `f9400be8` | `ldr x8,[sp,#0x10]` | 取 `gmu` |
| `0xffffff80087dae78` | `529f3294` | `mov w20,#0xf994` | |
| `0xffffff80087dae7c` | `72a00034` | `movk w20,#0x1,lsl#16` | `w20 = 0x1F994` |
| `0xffffff80087dae80` | `b948b908` | `ldr w8,[x8,#0x8b8]` | `gmu->idle_level` |
| `0xffffff80087dae84` | `7100051f` | `cmp w8,#1` | `idle_level < GPU_HW_SPTP_PC(2)` |
| `0xffffff80087dae90` | `97fff958` | `bl a6xx_gmu_sptprac_enable` | 条件调用（独立符号 `0x87d93f0`） |
| `0xffffff80087daea0` | `51003a81` | `sub w1,w20,#0xe` | **0x1F986 = A6XX_GMU_HFI_CTRL_INIT** |
| `0xffffff80087daea8` | `52800022` | `mov w2,#0x1` | **value = 1** |
| `0xffffff80087daeac` | `97ff30a3` | `bl gmu_core_regwrite` | |
| `0xffffff80087daeb4` | `51005294` | `sub w20,w20,#0x14` | **0x1F980 = A6XX_GMU_HFI_CTRL_STATUS**（轮询读地址） |
| `0xffffff80087daeb8` | `52800155` | `mov w21,#0xa` | `usleep_range(10,100)` |
| `0xffffff80087daebc` | `52800c96` | `mov w22,#0x64` | |
| `0xffffff80087daec0` | `91006518` | `add x24,x8,#0x19` | `deadline = jiffies + 25`（100 ms） |
| `0xffffff80087daed0` | `97ff3080` | `bl gmu_core_regread` | 循环读 |
| `0xffffff80087daed4` | `394063e8` | `ldrb w8,[sp,#0x18]` | 只取低字节 |
| `0xffffff80087daed8` | `37000288` | `tbnz w8,#0,0x87daf28` | **等 bit0（`BIT(0)`）置位** |
| `0xffffff80087daeec` | `eb08031f` | `cmp x24,x8` | 超时判断 |
| `0xffffff80087daef0` | `54fffea5` | `b.pl 0x87daec4` | 未超时继续 |
| `0xffffff80087daf0c`–`0x87daf1c` | `adrp/_dev_err` | | 失败日志字符串 `0xffffff800a8fa9b8` = `"GMU HFI init failed\n"`（镜像实测） |
| `0xffffff80087daf20` | `12800db5` | `mov w21,#-0x6e` | **-ETIMEDOUT** |
| `0xffffff80087daf28` | `d5033e9f` | `dsb st` | 源码 `wmb()`（"write to start HFI happens before sending a message"） |

### 4.2 `a6xx_rpmh_power_on_gpu()`（独立函数 `0xffffff80087dc5f8`，长 0x260 B）

源码 `:432-470`。用 gmutrace 在该函数范围内实测到的访问序列：

| 站点 | offsetwords | 动作 | 对应源码 |
|---|---|---|---|
| `0x87dc648` | `0x24542` | read（`A6XX_GPU_CC_GX_DOMAIN_MISC`） | `:444` |
| `0x87dc694` | `0x23B07` | write **2**（`BIT(1)`，`A6XX_GMU_RSCC_CONTROL_REQ`） | `:451` |
| `0x87dc6bc` / `0x87dc6ec` | `0x23B08` | read（`RSCC_CONTROL_ACK`，bit1 轮询，同一循环两次读点） | `:458` |
| `0x87dc770` / `0x87dc7d4` | `0x23501` | read（`A6XX_RSCC_SEQ_BUSY_DRV0`，==0 轮询） | `:463` |
| `0x87dc7ec` | `0x23B07` | write **0** | `:468` |
| `0x87dc818` | `0x1F840` | write **1**（`A6XX_GMU_CX_GMU_POWER_COUNTER_ENABLE`） | `:473`「Enable the power counter because it was disabled before slumber」 |

> 该函数是**独立符号**，因为它挂在 `gmu_dev_ops` 表上（多处引用），所以没有被内联；函数内轮询同样是
> `timed_poll_check` 的内联副本（jiffies+25、`usleep_range(10,100)`）。

### 4.3 `load_gmu_fw()`（等价于请求里的 `a6xx_gmu_fw_load`，内联）

源码 `:540-620`。二进制证据：

- `0x87da624: 97ff3311  bl gmu_core_blkwrite`（ITCM 分支，`w1 = 0x1B400`）
- `0x87db384: 97ff2fb9  bl gmu_core_blkwrite`（DTCM 分支）
- 两处之后都是 `dsb st`（`wmb()`），随后 `b 0x87da2fc`。
- `a6xx_gmu_blkwrite` 内部：`0x87a7294: f941b809  ldr x9,[x0,#0x370]`（`gmu_core.reg_virt`）→
  `0x87a72a8: 97e3b006  bl __memcpy_toio`，即 TCM 是 GMU 窗口内的 `memcpy_toio`，不是逐字 `regwrite`。

### 4.4 `timed_poll_check()`（全内联）

镜像里查不到符号；4 处内联副本形制一致，可归纳为：

```
deadline = jiffies_64 + 25            ; GMU_START_TIMEOUT=100ms, HZ=250
do {
    read(offset);  if ((val & mask) == expected) return 0;
    usleep_range(10, 100);
} while (jiffies_64 < deadline);
read(offset);  return ((val & mask) == expected) ? 0 : -ETIMEDOUT;
```

证据站点：`0x87dacc4`（FW_INIT_RESULT）、`0x87daec4`（HFI_CTRL_STATUS）、`0x87da664`（RSCC/RPMH）、
`0x87d9f70`（suspend 路径读 `0x23746`，属 `case GMU_SUSPEND`，不是冷启动）。

> 与源码 `timed_poll_check()` 的一处细节差异：源码超时单位是 ms，二进制里是 jiffies + 25（HZ=250 → 100 ms），
> 等价；最后多一次"收尾读"（`0x87dad14`）也与 kgsl 的实现一致（避免睡醒边界漏检）。

---

## 5. 基址寄存器链：GMU 块与 GPU 块是**两个**映射

### 5.1 两个写路径

| 路径 | 入口 | 基址字段 | 偏移换算 | 实际 store |
|---|---|---|---|---|
| **GMU 块**（`gmu_core_regwrite`） | `0xffffff80087a7138` | `device->gmu_core.reg_virt` @ `device+0x370` | `(offsetwords - gmu2gpu_offset) << 2`，`gmu2gpu_offset` @ `device+0x368` | `0x87a7244: b9000113  str w19,[x8]` |
| **GPU 块**（`ftbl->regwrite` = `adreno_regwrite`） | `0xffffff80087e3f98` | `device->reg_virt` @ `device+0x20` | `offsetwords << 2`（`offsetwords` 是 GPU 块内 dword 序号） | `0x87e4080: b9000114  str w20,[x8]` |

`gmu_core_regwrite` 的完整链（逐条）：

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087a714c` | `f941c408` | `ldr x8,[x0,#0x388]` | `device->gmu_core.flags` |
| `0xffffff80087a7154` | `363000a8` | `tbz w8,#6,...` | `GMU_ENABLED`（enum 第 7 项 = bit6）没置位 → `WARN` + `brk` |
| `0xffffff80087a7158` | `b9436808` | `ldr w8,[x0,#0x368]` | **`gmu2gpu_offset`** |
| `0xffffff80087a7160` | `6b14011f` | `cmp w8,w20` | `offsetwords >= gmu2gpu_offset` |
| `0xffffff80087a7180` | `b9436ea9` | `ldr w9,[x21,#0x36c]` | **`gmu_core.reg_len`**（GMU 窗口字节数） |
| `0xffffff80087a7184` | `4b080288` | `sub w8,w20,w8` | `offsetwords -= gmu2gpu_offset` |
| `0xffffff80087a7188` | `eb28493f` | `cmp x9,w8,uxtw #2` | `(offset-gmu2gpu_offset)*4 < reg_len` |
| `0xffffff80087a722c` | `b9436aa8` | `ldr w8,[x21,#0x368]` | 再次取 `gmu2gpu_offset`（tracepoint 之后重算） |
| `0xffffff80087a7230` | `f941baa9` | `ldr x9,[x21,#0x370]` | **`device->gmu_core.reg_virt`** |
| `0xffffff80087a7234` | `d5033e9f` | `dsb st` | 源码 `wmb()`（"previous writes post before this one"） |
| `0xffffff80087a7238` | `4b080288` | `sub w8,w20,w8` | |
| `0xffffff80087a723c` | `531e7508` | `lsl w8,w8,#2` | ×4 得字节偏移 |
| `0xffffff80087a7240` | `8b080128` | `add x8,x9,x8` | **`reg = reg_virt + ((offsetwords-gmu2gpu_offset)<<2)`** |
| `0xffffff80087a7244` | `b9000113` | `str w19,[x8]` | **唯一的 MMIO 写** |

`gmu_core_regread` 用同一组字段，读后 `dsb ld`：

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087a7114` | `f941b809` | `ldr x9,[x0,#0x370]` | `gmu_core.reg_virt` |
| `0xffffff80087a7118` | `531e7508` | `lsl w8,w8,#2` | |
| `0xffffff80087a711c` | `8b080128` | `add x8,x9,x8` | |
| `0xffffff80087a7120` | `b9400108` | `ldr w8,[x8]` | MMIO 读 |
| `0xffffff80087a7124` | `b9000048` | `str w8,[x2]` | 回写到调用者指针 |
| `0xffffff80087a7128` | `d5033d9f` | `dsb ld` | 源码 `rmb()` |

`adreno_regwrite`（GPU 块）对应链：

| 地址 | 编码字 | 指令 | 语义 |
|---|---|---|---|
| `0xffffff80087e3fac` | `b9402808` | `ldr w8,[x0,#0x28]` | **`device->reg_len`** |
| `0xffffff80087e3fb4` | `eb21491f` | `cmp x8,w1,uxtw #2` | `offsetwords*4 < reg_len` 越界检查 |
| `0xffffff80087e4070` | `f94012a8` | `ldr x8,[x21,#0x20]` | **`device->reg_virt`** |
| `0xffffff80087e4074` | `d5033e9f` | `dsb st` | |
| `0xffffff80087e4078` | `531e7669` | `lsl w9,w19,#2` | |
| `0xffffff80087e407c` | `8b090108` | `add x8,x8,x9` | |
| `0xffffff80087e4080` | `b9000114` | `str w20,[x8]` | **GPU 块 MMIO 写** |

### 5.2 `reg_virt` 从哪来

| 基址 | 建立点（源码） | 资源 | 地址来源 |
|---|---|---|---|
| `device->reg_virt` | `kgsl.c:5198` `devm_ioremap(device->dev, device->reg_phys, device->reg_len)` | GPU 寄存器块（DT `kgsl-3d0` 第一段） | `device->reg_phys` |
| `device->gmu_core.reg_virt` | `kgsl_gmu.c:982` `devm_ioremap(&gmu->pdev->dev, res->start, resource_size(res))` | `platform_get_resource_byname(gmu->pdev, IORESOURCE_MEM, "kgsl_gmu_reg")`（`kgsl_gmu.c:960-970`） | `gmu->reg_phys = res->start` |
| `gmu_core.gmu2gpu_offset` | `kgsl_gmu.c:1345` | — | **`(gmu->reg_phys - device->reg_phys) >> 2`** |
| `gmu_core.reg_len` | `kgsl_gmu.c:1346` | — | `gmu->reg_len`（GMU 窗口字节数） |

### 5.3 DT 实测：`gmu2gpu_offset = 0x1A800`

`hw-dump/dt-gpu-nodes.txt`（从设备读出的 FDT）解析出的 `reg` 属性：

| 节点 | reg[0] 基址 | 长度 |
|---|---|---|
| `qcom,kgsl-3d0@3d00000` | `0x03D00000` | `0x40000` |
| `qcom,gmu@3d6a000` | `0x03D6A000` | `0x30000` |

```
gmu2gpu_offset = (0x03D6A000 - 0x03D00000) >> 2 = 0x6A000 >> 2 = 0x1A800
```

由此得到本报告里所有寄存器写的确切落点：

| 逻辑寄存器 | offsetwords（GPU 块编号） | 窗口内字节偏移 | 物理地址（GMU 窗口 `0x03D6A000` 起） |
|---|---|---|---|
| `A6XX_GBIF_HALT` | `0x3C45` | `0x3C45*4 = 0xF114` | **`0x03D0F114`**（GPU 块） |
| `CM3_SYSRESET` | `0x1F800` | `(0x1F800-0x1A800)*4 = 0x14000` | **`0x03D7E000`**（GMU 块） |
| `CM3_FW_INIT_RESULT` | `0x1F81C` | `0x14070` | `0x03D7E070` |
| `PWR_COL_CP_RESP` | `0x1F901` | `0x14404` | `0x03D7E404` |
| `AHB_FENCE_RANGE_0` | `0x23B11` | `(0x23B11-0x1A800)*4 = 0x24C44` | `0x03D8EC44` |

> 这正是源码 `kgsl_regwrite()` 的两级判定：`A6XX_GBIF_HALT=0x3C45` 落在 GPU 块（`0x3C45*4 < 0x40000`），
> 走 `ftbl->regwrite`；而 `0x1F800` 等（`0x1F800*4 = 0x7E000 > 0x40000`）不在 GPU 块内，必须走
> `gmu_core_is_register_offset` → `gmu_core_regwrite`。**二进制里 0x87da588–0x87da594 的越界比较
> （`reg_len` vs `0xF115`）就是这段源码的落地证据。**

### 5.4 结论

**两个独立映射，不是同一个。**

- 内核把 GMU 窗口单独 `devm_ioremap` 成 `device->gmu_core.reg_virt`（`0x03D6A000+0x30000`），
  与 GPU 块 `device->reg_virt`（`0x03D00000+0x40000`）是两个不同的 `__iomem` 指针；
- 两者物理上相邻/嵌套（GMU 窗口在 GPU 区间内的 `+0x6A000` 处），但**软件基址、长度、结构字段都不同**；
- 偏移换算靠 `gmu2gpu_offset = 0x1A800`：GMU 写用 `(offsetwords - 0x1A800)*4`，GPU 写用 `offsetwords*4`；
- 因此同一个"dword 编号体系"（源码里的 `A6XX_GMU_*` 都用 GPU 块编号）在两条路径上落到不同基址，
  误用会把 GMU 寄存器写到 GPU 块里（或反之）。

---

## 6. 与源码的一致性核对 + 差异清单

### 6.1 与厂商源码（`mirror/refs/Xiaomi_Kernel_OpenSource`）的对照

| 检查项 | 源码 | 二进制 | 结论 |
|---|---|---|---|
| `a6xx_gmu_start` 四步顺序 | GBIF→CP_RESP→SYSRESET→poll | `0x87da5ac`→`0x87dacb0`→`0x87dacc0`→`0x87dace8` | ✅ 一致 |
| `GBIF_HALT` 值 | `0x0`（`kgsl_regwrite`） | `w1=0x3C45, w2=0`（`0x87da59c/0x87da5a4`） | ✅ |
| `PWR_COL_CP_RESP` | `gmu->log_wptr_retention` | `ldr w2,[x26,#0xb68]`（`0x87daca4`） | ✅（运行期值） |
| `CM3_SYSRESET` | `0` | `w1=0x1F800, w2=0`（`0x87dacb8/bc`） | ✅ |
| `wmb()` | `wmb()` | `dsb st`（`0x87dacc8`） | ✅ |
| poll 掩码/期望 | `<=0x20010004` → `0xFFFFFFFF/0xBABEFACE`，否则 `0x1FF/0x100` | `csinv/csel`（`0x87da560/564`） | ✅ |
| poll 超时 | `GMU_START_TIMEOUT=100ms` | jiffies+25（HZ=250） | ✅ |
| `FAL_INTF` | 条件 `veto_fal10`，值 1 | `0x87d9dd8 cbz` 守卫，`0x87d9de8` 写 0x1F8F0=1 | ✅（**条件写**） |
| `GENERAL_7` | 冷启动 1 | `0x87d9df8/0x87d9e04`，0x1F9CC=1 | ✅ |
| `CM3_FW_INIT_RESULT` | 0 | `0x87da2fc/0x87da30c` | ✅ |
| `CM3_BOOT_CONFIG` | `gmu->load_mode`（TCM_BOOT=2） | `0x87da310` 读 `[gmu+0x8a8]`，且前文 `cmp #2` | ✅ |
| `HFI_QTBL_ADDR/INFO` | `hfi_mem->gmuaddr` / 1 | `0x87da330/0x87da340` | ✅ |
| `AHB_FENCE_RANGE_0` | `0x80A008A0` | `0x87da348/350` 构造 `0x80A008A0` | ✅ |
| `CM3_CFG` | `0x4052` | `0x87da364` | ✅ |
| `HFI_SFR_ADDR` | chipid 压缩 | `0x87da370`–`0x87da394` | ✅ |
| `PWR_COL_CP_MSG` | `(gmuaddr&0xFFFFF000) OR size` | `0x87da3a8` `and #0xfffff000` | ✅（`LOGMEM_SIZE=SZ_4K` → size=0，常量折叠） |
| `power_config` 四写 | `0x1F40F/0x1F400/0x1F401/0x1F8C0=0x09C40400` | `0x87da3b4/3c4/3d4/3e4` | ✅ |
| `RPMH_CTRL` OR `0xf11` | `regrmw(mask=0, bits=0xf11)` | `0x87da42c`：`w3=0xf11`，`w2=0` | ✅ |
| version 5 读 | DTCM+0xFF8..0xFFC | `0x87da4e4..0x87da524` | ✅ |
| `HFI_CTRL_INIT=1` + poll bit0 | 1 / `BIT(0)` | `0x87daea0` / `0x87daed8 tbnz #0` | ✅ |

**结论：在值、顺序、缺失、多出四个维度上，二进制与厂商源码没有不一致。**
仅有的"结构差异"都是源码本身的条件/运行期值：

1. `FAL_INTF` 写是**条件**的（`veto_fal10` 字节为 0 时整条跳过）——不是无条件写。
2. `GBIF_HALT` 写是**条件**的（非 a6xx 或 a630 跳过；GPU 块越界时走 GMU 兜底分支）。
3. `CM3_BOOT_CONFIG`、`HFI_QTBL_ADDR`、`PWR_COL_CP_MSG`、`CP_RESP` 的值来自运行期结构体，不是立即数。
4. 二进制里 `a6xx_gmu_start` **没有**"先写 `CM3_SYSRESET=1` 再写 0"的动作——源码本来就没有；断言复位只在
   `a6xx_gmu_suspend()`（`0x87daa7c: mov w1,#0x1f800` / `0x87daa80: mov w2,#0x1`）和 stop 路径出现。

### 6.2 与**本仓库 kit**（`mirror/UniXNU-dagu/package/A650/A650Gmu.c`）的对照 —— 这里有真实差异

kit 用"GMU 窗口相对 dword"编号（`GMU_CM3_SYSRESET = 0x5000`），与二进制 `0x1F800-0x1A800 = 0x5000` **同址**，
数值层面对得上；差异在**动作集合与顺序**：

| # | kit 行为（`A650Gmu.c`） | 二进制/厂商行为 | 判定 |
|---|---|---|---|
| 1 | phase 6 先 `GMU_CM3_SYSRESET = 1`，再 `PWR_COL_CP_RESP = 0`，再 `= 0`（`:267-271`） | **只写 `SYSRESET=0`**；`CP_RESP = gmu->log_wptr_retention` | **多出**一次复位断言；`CP_RESP` 值不同（kit 写 0） |
| 2 | 全文件没有 `GBIF_HALT(0x3C45)` 的任何写 | 冷启动前**必写** `GBIF_HALT=0`（a6xx 且非 630） | **缺失**（厂商注释：reset 序列可能留下 GBIF halt） |
| 3 | 写 `GMU_CX_FALNEXT_INTF(0x50F1)=1` + `GMU_CX_FAL_INTF(0x50F0)=1`（`:203`），无条件 | 只写 `FAL_INTF(0x1F8F0)=1`，且条件 `veto_fal10`；**全镜像无 0x1F8F1 写** | **多出** FALNEXT；FAL_INTF 少了条件 |
| 4 | `GMU_CM3_BOOT_CONFIG = 2` | 读 `gmu->load_mode`，静态值 2 | ✅ |
| 5 | `FENCE_RANGE = 0x80A008A0`（头注释已修上游的 `0x802800A0`） | `0x80A008A0` | ✅ |
| 6 | chipid 压缩 `(id&0xFFFF0000) OR ((id<<4)&0xF000) OR ((id<<8)&0xF00)` | `(id&0xFFFF0000) OR ((id<<4)&0xFF000) OR (ubfiz(id,8,8))` | 对 A650（minor=0,patch=2）结果同为 `0x06050200`；仅 minor≥0x10 时位宽不同 |
| 7 | `PWR_COL_CP_MSG = log.iova OR (bytes/4096-1)` | `gmuaddr & 0xFFFFF000 OR (LOGMEM_SIZE/4K-1)&0xFF` | 等价（低 8 位实现细节不同） |
| 8 | 轮询用 `now_us` 计时、`poll_budget` 次、100us 间隔 | jiffies+25 tick、`usleep_range(10,100)`、末尾补读 | 语义等价，单位不同（kit 不用 jiffies） |

> 也就是说：**"源码→二进制"这一层是对的；但把 kit 当作"源码"时，kit 与厂商冷启动有 3 处实质差异
> （多一次 SYSRESET 断言、CP_RESP 写 0、缺 GBIF_HALT）+ 1 处多写 FALNEXT。**
> 这 4 条里最可能影响上电的是 `GBIF_HALT`（厂商专门为"reset 后 GBIF 仍停"补的）与 `CP_RESP`
> （log wptr 保留值决定 GMU 日志环的写指针初值）。

---

## 7. 未取得 / 限制

1. **符号缺失**：`a6xx_gmu_start`、`a6xx_gmu_fw_start`、`a6xx_gmu_hfi_start`、`a6xx_gmu_power_config`、
   `load_gmu_version_info`、`a6xx_gmu_fw_load`、`timed_poll_check` 在 `kallsyms.txt` 中均**未取得**；
   本报告用内联副本的地址区间与指令逐条对齐源码，**没有**符号级函数边界。若需符号级确认，只能靠
   `objdump --dwarf` 或编译器 map（本镜像无调试信息）。
2. **运行期值不可静态读出**：`gmu->log_wptr_retention`、`gmu->hfi_mem->gmuaddr`、`gmu->gmu_log->gmuaddr`、
   `adreno_dev->chipid`、`gmu->idle_level` 都是内存读（`ldr`），本报告只能给出"从哪个字段读"，
   不能给出该 SoC 本次启动的实际数值。`CM3_BOOT_CONFIG=2` 是唯一能静态钉死的（源码无条件赋值 + 二进制 `cmp #2` 守卫）。
3. **`ftbl->regwrite` 是运行期间接调用**（`blr x8`，`x8 = [device+0x3D8]+8`）；本报告按源码
   `adreno.c:4105 .regwrite = adreno_regwrite` 认定目标为 `adreno_regwrite(0x87e3f98)`，
   并用该函数体内的 `device+0x20/0x28` 访问模式交叉验证（未读运行期 ftbl 表）。
4. **`0x23746`（suspend 路径轮询读）** 在 `a6xx_reg.h` 里没有对应宏名，未进一步定名（不属于冷启动）。
5. **未做动态验证**：没有设备/仿真器执行路径；"顺序"结论来自控制流（`b`/`b.eq`/`cbz` 显式边），
   不是执行 trace。若要证明运行期真的走到某分支，需要在设备上打点（超出本任务只读范围）。

---

## 8. 复现命令

```bash
# 1) 反汇编（复用仓库已有切片）
NDK=/c/Users/12189/AppData/Local/Android/Sdk/ndk/27.0.12077973/toolchains/llvm/prebuilt/windows-x86_64/bin
"$NDK/llvm-objdump.exe" -d --triple=aarch64-linux-gnu hw-dump/fw-os2/kgmu-320k.elf > _scratch/gmubin/gmu.asm

# 2) 数据流：还原每次 gmu_core_reg{write,read,rmw} 的 offset/value
python _scratch/gmubin/gmutrace.py _scratch/gmubin/gmu.asm hw-dump/fw-os2/kallsyms.txt \
       hw-dump/fw-os2/kernel-Image 0xffffff80087d9d68 0xffffff80087db758 > _scratch/gmubin/trace_pwrctrl.txt

# 3) 带符号注释的清单
python _scratch/gmubin/annot.py _scratch/gmubin/gmu.asm hw-dump/fw-os2/kallsyms.txt \
       hw-dump/fw-os2/kernel-Image 0xffffff80087da530 0xffffff80087dad30

# 4) 符号存在性
grep -nE " (a6xx_gmu_start|a6xx_gmu_fw_start|a6xx_gmu_hfi_start|a6xx_gmu_power_config|load_gmu_version_info|timed_poll_check)$" hw-dump/fw-os2/kallsyms.txt
```

产物（不入库）：`_scratch/gmubin/gmu.asm`、`trace_pwrctrl.txt`、`pwrctrl_annot.txt`、`gmutrace.py`、`annot.py`。

---

## 9. 一句话回答

**二进制里 GMU 冷启动的寄存器写入与厂商源码逐条一致（含四步顺序、`0x80A008A0`、`0x4052`、`CM3_SYSRESET=0`、
`CM3_FW_INIT_RESULT` 轮询掩码/超时），没有 config/宏裁掉，也没有编译器重排；但所有相关函数都被内联进
`a6xx_gmu_rpmh_gpu_pwrctrl`（`0xffffff80087d9d68`），kallsyms 里查不到独立符号。GMU 块与 GPU 块是
两个独立 ioremap（`device+0x370` vs `device+0x20`），靠 `gmu2gpu_offset=0x1A800` 换算。**

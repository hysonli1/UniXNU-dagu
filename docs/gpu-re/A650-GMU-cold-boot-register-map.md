# A650 GMU 冷启动：寄存器 / 值 / 延时 全表（厂商 4.19.157）

依据：`mirror/refs/Xiaomi_Kernel_OpenSource`（小米 kona 内核 4.19.157）`drivers/gpu/msm/`。
每条都带 文件:行；宏值来自 `a6xx_reg.h`、`kgsl_gmu.h`。
偏移一律 **dword 偏移（源码原值）** 与 **字节偏移 = dword*4**，并给出块内绝对地址。

块基址（DT `stock-gpu-nodes.txt` / kit `A650Gmu.h`）：
| 块 | 基址 | 大小 | 来源 |
|---|---|---|---|
| GMU | 0x03d6a000 | 0x30000 | DT `qcom,gmu@3d6a000` reg[0] |
| PDC | 0x0b290000 | 0x10000 | DT reg[1] |
| GPU | 0x03d00000 | 0x40000 | `kgsl_3d0_reg_memory` |
| RSCC | 0x03de0000 | 0x10000 | kit `A650Gmu.h`（读 RSCC_SEQ_BUSY 成功） |
| GPUCC | 0x03d90000 | 0x9000 | DT `qcom,gpucc@3d90000` |

访问实现（关键语义）：
- `gmu_core_regwrite()`：先 `wmb()` **再**裸写 `__raw_writel`。arm64 上 `wmb()=dsb(st)`（`arch/arm64/include/asm/barrier.h:39`）——它等的是**之前**所有写完成，本次写本身仍是 posted。`kgsl_gmu_core.c:221-241`
- `gmu_core_regread()`：`__raw_readl`，**读之后** `rmb()=dsb(ld)`（同 `barrier.h:38`）。`kgsl_gmu_core.c:199-219`；RSCC/PDC 的 `_regwrite()` 完全无屏障，17+2 条写只由 `:279` 一条 `wmb()` 收口
- `gmu_core_regwrite/read` 内部先 `offsetwords -= gmu2gpu_offset`（=(0x3d6a000-0x3d00000)/4 = 0x1A800），再 `reg_virt + (offset<<2)`。`kgsl_gmu_core.c:208-210,232-233`
- 轮询：`timed_poll_check()` = do{ 读; 命中即返回; `usleep_range(10,100)`; }while(!time_after(jiffies, t))，t = 现在 + `msecs_to_jiffies(timeout)`。`adreno_a6xx.h:185-208`
- 超时常量：`GMU_START_TIMEOUT 100ms`、`GPU_START_TIMEOUT 100ms`、`GPU_RESET_TIMEOUT 1ms`。`adreno_a6xx_gmu.c:291-295`

---

## 一、冷启动写序（`a6xx_gmu_fw_start`，GMU_COLD_BOOT）

| # | 动作 | 宏 | dword | 块内字节 | 值 | 出处 |
|---|---|---|---|---|---|---|
| 1 | W | A6XX_GPU_GMU_CX_GMU_CX_FAL_INTF | 0x1F8F0 | 0x7E3C0 | 1（veto FAL10；a650 `veto_fal10=true`） | adreno_a6xx_gmu.c:1058-1060 |
| 2 | W | A6XX_GMU_GENERAL_7 | 0x1F9CC | 0x7E730 | 1（TCM retention） | :1065 |
| 3 | R/W | RSCC 全套（仅"每次上电的第一次"，由 `GMU_BOOT_INIT_DONE` 位决定） | 见下 §二 | | | :1067-1071 |
| 4 | W | A6XX_GMU_CM3_ITCM_START + Δ/4 | 0x1B400 | 0x6D000 | 固件 ITCM 块 | :577（load_gmu_fw） |
| 5 | W | A6XX_GMU_CM3_DTCM_START + Δ/4 | 0x1C400 | 0x71000 | 固件 DTCM 块 | :575-577 |
| 6 | memcpy | 其余块 → 主机内存（GMU 经自己的 SMMU 读） | — | — | | :578-583 |
| 7 | wmb | — | — | — | 等固件写完 | :589 |
| 8 | W | A6XX_GMU_CM3_FW_INIT_RESULT | 0x1F81C | 0x7E070 | 0 | :1096 |
| 9 | W | A6XX_GMU_CM3_BOOT_CONFIG | 0x1F801 | 0x7E004 | `gmu->load_mode`（TCM_BOOT=2） | :1097 |
| 10 | W | A6XX_GMU_HFI_QTBL_ADDR | 0x1F985 | 0x7E614 | hfi 区的 GMU IOVA | :1099-1100 |
| 11 | W | A6XX_GMU_HFI_QTBL_INFO | 0x1F984 | 0x7E610 | 1 | :1101 |
| 12 | W | A6XX_GMU_AHB_FENCE_RANGE_0 | 0x23B11 | 0x8EC44 | 0x80A008A0 | :1103-1104（宏 :1024） |
| 13 | W | A6XX_GMU_CM3_CFG | 0x1F82D | 0x7E0B4 | 0x4052（清 NMI 位） | :1111 |
| 14 | W | A6XX_GMU_HFI_SFR_ADDR | 0x1F982 | 0x7E608 | chipid 压缩值 | :1116-1126 |
| 15 | W | A6XX_GPU_GMU_CX_GMU_PWR_COL_CP_MSG | 0x1F900 | 0x7E400 | (log&0xFFFFF000)｜(LOGMEM_SIZE/4K-1) | :1129-1132 |
| 16 | W | a6xx_gmu_power_config（见 §三） | | | | :1135 |
| 17 | R×5 | DTCM 字节 0x3FE0/0x3FE4/0x3FE8/0x3FEC/0x3FF0（= 宏 `DTCM_START+0xFF8..0xFFC` words） | 块内 0xAFE0..0xAFF0 | 固件版本 5 个字（core/core_dev/pwr/pwr_dev/hfi） | :1026-1041 |
| 18 | W | A6XX_GBIF_HALT（**GPU 块**，`kgsl_regwrite`） | 0x3C45 | 0xF114 | 0（清 GBIF halt） | :380-381 |
| 19 | W | A6XX_GPU_GMU_CX_GMU_PWR_COL_CP_RESP | 0x1F901 | 0x7E404 | `gmu->log_wptr_retention`（冷启动=0） | :384-385 |
| 20 | **W** | **A6XX_GMU_CM3_SYSRESET** | **0x1F800** | **0x7E000** | **0（释放 M3）** | **:388** |
| 21 | wmb | — | — | — | `wmb()=dsb(st)`：**等这次写到达 GMU CSR**（写完成应答），但不保证 FW 已开始执行 | :390 |
| 22 | 轮询 | A6XX_GMU_CM3_FW_INIT_RESULT | 0x1F81C | 0x7E070 | `(v & mask)==ready`，100 ms | :391-393 |
| 23 | （Q） | `ADRENO_QUIRK_HFI_USE_REG` 时 `a6xx_gmu_gfx_rail_on()` | — | — | 打开 GX rail | :1144-1150 |
| 24 | （Q） | `idle_level < GPU_HW_SPTP_PC` 时 `a6xx_gmu_sptprac_enable()`（a650 `has_sptprac_gdsc=false` → **实际是 no-op**） | — | — | | :1152-1156 |
| 25 | W | A6XX_GMU_HFI_CTRL_INIT | 0x1F986 | 0x7E618 | 1 | :418 |
| 26 | 轮询 | A6XX_GMU_HFI_CTRL_STATUS | 0x1F980 | 0x7E600 | bit0==1，100 ms | :420-424 |
| 27 | wmb | — | — | — | | :1163 |

`ready/mask` 的取法（:366-373）：
- `mask = 0x1FF`，`ready = 0x100`，当 `ver.core > 0x20010004`
- 否则 `mask = 0xFFFFFFFF`，`ready = 0xBABEFACE`
**注意**：`ver.core`（DTCM 字节 0x3FE0）**就在固件镜像里**——blk6 覆盖 DTCM 0x3FDC..0x3FF3，静态值是 **0x20010008**（> 0x20010004 → mask=0x1FF / ready=0x100，与固件成功路径写的 0x100 自洽）。
冷/热启动只看 `GMU_BOOT_INIT_DONE` 位（`adreno_a6xx_gmu.c:1067`，全树从不清除），`gmu_start()` 永远传 `GMU_COLD_BOOT`。

**全程唯一的延时**：轮询循环里的 `usleep_range(10, 100)`。除此之外没有任何 msleep/udelay。
**全程的屏障**：`load_gmu_fw` 尾、RSC/PDC ucode 尾、SYSRESET 后、HFI_CTRL_INIT 后各一个 `wmb()`；外加每次 regwrite 前的 `wmb()`、每次 regread 后的 `rmb()`。arm64 上分别是 `dsb(st)`/`dsb(st)`/`dsb(ld)`（`arch/arm64/include/asm/barrier.h:37-39`），即**每次都等实际完成**，不是 `dmb` 级别的弱序。

---

## 二、RSC / PDC ucode（只在上电后第一次执行）

`a6xx_load_rsc_ucode()`（:70-112），RSCC 块 0x3de0000，a650 走 `adreno_is_a650_family()` 分支：

| dword | 字节 | 值 |
|---|---|---|
| 0x004 RSC_STATUS0_DRV0 | 0x010 | 1<<24（关 SDE clock gating） |
| 0x00B PDC_SLAVE_ID_DRV0 | 0x02C | 1 |
| 0x00E HIDDEN_TCS_CMD0_DATA | 0x038 | 0 |
| 0x00D HIDDEN_TCS_CMD0_ADDR | 0x034 | 0 |
| 0x010 (DATA+2) | 0x040 | 0 |
| 0x00F (ADDR+2) | 0x03C | 0 |
| 0x012 (DATA+4) | 0x048 | 0x80000000 |
| 0x011 (ADDR+4) | 0x044 | 0 |
| 0x100 OVERRIDE_START_ADDR | 0x400 | 0 |
| 0x008 PDC_SEQ_START_ADDR | 0x020 | 0x4520 |
| 0x009 PDC_MATCH_VALUE_LO | 0x024 | 0x4510 |
| 0x00A PDC_MATCH_VALUE_HI | 0x028 | 0x4514 |
| 0x180..0x184 SEQ_MEM_0_DRV0 | 0x600..0x610 | **0xEAAAE5A0, 0xE1A1EBAB, 0xA2E0A581, 0xECAC82E2, 0x0020EDAD** |

`a6xx_load_pdc_ucode()`（:114-282）：a650 `pdc_in_aop=true`（:186-188 直接 goto done），只做：
- PDC 块 0x0b290000：0x1148 PDC_GPU_SEQ_START_ADDR = 0（字节 0x4520）
- PDC 块 0x0b290000：0x1140 PDC_GPU_ENABLE_PDC = 0x80000001（字节 0x4500）
- `wmb()`（:279）

---

## 三、`a6xx_gmu_power_config()`（:311-357）

| 宏 | dword | 字节 | 值 |
|---|---|---|---|
| A6XX_GMU_SYS_BUS_CONFIG | 0x1F40F | 0x7C03C | 1 |
| A6XX_GMU_ICACHE_CONFIG | 0x1F400 | 0x7C000 | 1 |
| A6XX_GMU_DCACHE_CONFIG | 0x1F401 | 0x7C004 | 1 |
| A6XX_GMU_PWR_COL_INTER_FRAME_CTRL | 0x1F8C0 | 0x7E300 | 0x9C40400 |
| 按 `gmu->idle_level` 级联（fall-through）：<br>GPU_HW_MIN_VOLT: RPMH_CTRL |= BIT(12)，RPMH_HYST_CTRL = 0xFA0<br>GPU_HW_NAP: GPU_NAP_CTRL |= BIT(0)<br>GPU_HW_IFPC: PWR_COL_INTER_FRAME_HYST = 0x000A1680，PWR_COL_INTER_FRAME_CTRL |= BIT(1)\|BIT(0)<br>GPU_HW_SPTP_PC: PWR_COL_SPTPRAC_HYST = 0x000A1680，PWR_COL_INTER_FRAME_CTRL |= BIT(2)\|BIT(0) | 0x1F8E8 / 0x1F8E9 / 0x1F8E4 / 0x1F8C1 / 0x1F8C2 | | |
| `ADRENO_RPMH` 时 A6XX_GMU_RPMH_CTRL \|= **RPMH_ENABLE_MASK = 0xF11** | 0x1F8E8 | 0x7E3A0 | |

掩码常量（`kgsl_gmu.h:34-52`）：`SPTP_ENABLE_MASK=0x5`、`IFPC_ENABLE_MASK=0x3`、`HW_NAP_ENABLE_MASK=0x1`、`MIN_BW_ENABLE_MASK=BIT(12)`、`MIN_BW_HYST=0xFA0`、`RPMH_ENABLE_MASK=BIT(0)|BIT(4)|BIT(8)|BIT(9)|BIT(10)|BIT(11)=0xF11`。

---

## 四、与 dagu kit（`UniXNU-dagu/package/A650/A650Gmu.c`）的逐条对照

我们的 phase 编号与厂商顺序一致，偏差只有四处：

| 偏差 | 厂商 | 我们 | 风险 |
|---|---|---|---|
| **D1 RSC/PDC ucode** | 上电第一次必写（§二全套） | `rscPreprogrammed = 1`（A650Gmu.c:206）→ **整段跳过**，理由"bootloader 已经为开机 logo 启动过 GPU" | **未验证的假设**；若 bootloader 没写，RSC 序列器里是垃圾，CM3 一启动就可能驱动 RSC 做出错误动作 |
| **D2 HFI 队列表** | size=54(dwords)、qhdr0=6、qhdr_size=12、num_q=4、num_active_q=4；start_addr = iova+0xE0+i*0x1000；type=0x0A00/0x0A01/**0x2802**/**0x1403**；status=1,1,1,**0**（kgsl_hfi.c:206-223、kgsl_hfi.h:112-150） | size=**168**、num_q=**3**、num_active_q=**3**、start_addr=**iova+(q+1)*0x1000**、type=**0x0A00/0x0A01/0x0A02**、status=**1,1,1**（UniXNU/kits/AdrenoFirmware/AdrenoHfi.c:37-42） | CM3 解析 QTBL 时读到错的 size/地址/队列号 |
| D3 版本读 | 读 DTCM+0xFF8..0xFFC 五个字 | 只读 0xFF8（A650Gmu.c:305 附近） | 无（只影响 mask/ready 选择） |
| D4 内存清零 | 不零 | 把 icache 区 16MB-16KB、dummy、log 全零（A650Gmu.c:~253） | 只是慢，不致命 |

其余逐条一致（FAL 1、GENERAL_7 1、8 个启动寄存器、power_config、GBIF_HALT 0、CP_RESP、SYSRESET 0、HFI_CTRL_INIT 1、值相同、顺序相同）。
`RPMH_CTRL` 我们 OR 的 0xF11 恰好等于厂商的 `RPMH_ENABLE_MASK`。

---

## 五、关于"写 CM3_SYSRESET=0 就死机"

1. `dagu_gpu_write32()` 是裸 volatile store，**写后不屏障**（DaguA650Platform.cpp:879-890），所以 CPU 不可能停在这条 store 上。
2. 反过来看厂商：它在同一位置后面跟的 `wmb()=dsb(st)`（:390）**会等这次写拿到应答**。Android 在这块硬件上能正常开机，说明 GMU 块会正常应答这次释放写——**“写本身卡总线”可以直接排除**，剩下只能是它**之后**发生的事：①紧接着的 load（A650Gmu.c:375）或 poll 读不到响应；②固件把 GMU/GPU 弄挂后再访问就挂；③posted write 的错误响应以 SError 异步到达（与 stub 反证矛盾，优先级最低）。
3. 已证伪：stub 固件（36 字节 `b .`）走完同一条路径，phase 66/67 打印、轮询超时、机器存活（`bootlog/boot-v14-release-nodsb-20261124/msgbuf.txt`）。**所以"释放复位"本身不致命，致命的是 CM3 真的开始执行厂商固件。**
4. 仍是 unverified 的三件事，按顺序验证（都是只读，先做 1）：

**检查 0（改一行 kprintf，零风险）：这个上电周期 GMU 到底跑过没有**
把 phase 61 读到的 `r->firmware_version` 打出来。它在 DTCM 字节 0x3FE0，而固件镜像 blk6 正好覆盖 0x3FDC..0x3FF3，**静态值应当是 0x20010008**：
- 读到 `0x20010008` → DTCM 载入位置正确，且 mask=0x1FF / ready=0x100 的选择与固件自洽（固件成功路径在 0x8CB2 写 0x100，失败路径在 0x1A8E 写 0x101）；
- 读到别的值 → **DTCM 块根本没落到 CM3 要读的地方**，那它当然起不来，先修这个；
- 顺带看 `fw_init`：`0x100`=成功、`0x101`=固件自己走了失败路径、`0x0`=卡在无超时自旋（固件 0x62DC 等 `HFI_QTBL_INFO`，0x9582/0x9592/0x95AE/0x95B6/0x95C0 等 `GX_GDSCR` / `SPTPRAC` 状态位）。

**检查 1（只读，0 风险）：RSC/PDC 是否真的已被写**
```
RSCC 0x3de0000 + 0x600 .. 0x610 : 期望 EAAAE5A0 E1A1EBAB A2E0A581 ECAC82E2 0020EDAD
RSCC 0x3de0000 + 0x400 (OVERRIDE_START_ADDR) : 期望 0
RSCC 0x3de0000 + 0x020 (PDC_SEQ_START_ADDR) : 期望 0x4520
PDC  0xb290000 + 0x4500 (ENABLE_PDC) : 期望 0x80000001
PDC  0xb290000 + 0x4520 (SEQ_START_ADDR) : 期望 0
```
全对 → D1 的假设成立，跳过是安全的，问题在别处。
任一不对（尤其 SEQ_MEM 全 0）→ D1 就是当前最大的坑，必须把 `rscPreprogrammed` 改回 0 再试。

**检查 2（单变量）：释放后 100 ms 内不碰 GMU 块**
在 A650Gmu.c:371 之后，把 375 的读和 382 的 poll 都跳过，只 `enter_phase(66)` → `IODelay(1000)` ×100（每 10 ms 打一行）→ 返回成功。
- 机器死在某一行 → 固件自己在某个时刻把 SoC 弄挂了（与检查 1 的结论合看）
- 机器活到 100 ms → 释放没问题，**是我们释放后的那次 GMU 读挂住**，即 GMU 的 AHB slave 被固件弄停了（D2/QTBL 或 GMU 自己的 SMMU 上下文）

**检查 3：修 QTBL（D2）**
按厂商布局重写 `AdrenoHfiInitializeStopped`（device 侧覆盖一份：54 dwords / 4 队列 / +0xE0 / 0x0A00,0x0A01,0x2802,0x1403 / status 1,1,1,0），CM3 解析表就不会读到错地址。

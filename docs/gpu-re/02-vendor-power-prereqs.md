# 02 — 厂商内核（Linux 4.19.157 / 小米 kona）Adreno 650 GMU 上电前置条件

> 只读分析产物。**没有修改任何源码，没有编译**。
> 源码根：`mirror/refs/Xiaomi_Kernel_OpenSource/`（下文所有 `文件:行` 均相对此根）。
> 快照版本：`Makefile` → `VERSION=4 PATCHLEVEL=19 SUBLEVEL=157`（`Makefile:5-7`）。
> 驱动：高通下游 KGSL（`drivers/gpu/msm/`），**不是**上游 `drm/msm`。

## 0. 口径声明（先读这段，避免把"表"当成 DT 的替代品）

这份快照里，**a650 的 clk / regulator / GDSC 名字与顺序不在驱动 C 代码的表里**，而是从设备树读出来的：

| 对象 | 驱动侧来源 | 名字/顺序的真正来源 |
|---|---|---|
| GPU 侧时钟 | 固定白名单 `clocks[]`（18 项，`kgsl_pwrctrl.c:36-55`），按 GPU 节点 `clock-names` 匹配后填入 `pwr->grp_clks[i]`（`kgsl_pwrctrl.c:2068-2098`） | GPU DT 节点 `clock-names` 的顺序（但索引由白名单决定） |
| GPU 侧稳压器 | `regulator-names` 逐名 `devm_regulator_get`，最多 2 个（`kgsl_pwrctrl.c:2039-2066`，`KGSL_MAX_REGULATORS=2` 见 `kgsl_pwrctrl.h:27`）；无该属性时回退 legacy `"vdd"`、`"vddcx"`（`kgsl_pwrctrl.c:2024-2037`） | GPU DT 节点 `regulator-names` |
| **GMU 时钟** | `of_property_for_each_string(node,"clock-names")` → `devm_clk_get`，**完全按 DT 顺序**存入 `gmu->clks[]`，上限 `MAX_GMU_CLKS=7`（`kgsl_gmu.c:992-1018`，`kgsl_gmu_core.h:24`） | GMU DT 节点 `clock-names` |
| **GMU 稳压器/GDSC** | 只接受两个名字：`"vddcx"→gmu->cx_gdsc`、`"vdd"→gmu->gx_gdsc`；其它名字直接 `-ENODEV` 导致 probe 失败（`kgsl_gmu.c:1060-1092`） | GMU DT 节点 `regulator-names` |
| GDSC 实例本体 | 由 `drivers/clk/qcom/gdsc-regulator.c` 以 `compatible="qcom,gdsc"` 注册成 regulator（`gdsc-regulator.c:998`） | DT 里的 `qcom,gdsc` 节点（名字即 regulator supply 名） |

**结论**：本快照**不含** kona 的 GPU/GMU 设备树节点（`arch/arm64/boot/dts/qcom/` 下只有 `kona-mtp.dtsi` 这一层 overlay，它 include 的 `kona.dtsi`/`kona-gpu.dtsi` 等文件不在快照内）。所以"a650 的 clk 表/regulator 表/GDSC 表的确切名字与顺序"在本快照里**未体现**，只能给出驱动侧的**接受规则与上限**（详见 §2）。

---

## 1. 按执行顺序的完整清单

分三张表：**A = probe/init（不上电、不碰 GMU 寄存器）**，**B = GMU 冷启动上电**，**C = GPU(GX) 上电/关机路径**。

### 表 A — probe / init 阶段（无 GMU 上电）

| 序号 | 阶段/函数+文件:行 | 类别 | 对象名 | 动作 | 依赖关系（必须在谁之前/之后） | 延时/超时 | 依据（文件:行） |
|---|---|---|---|---|---|---|---|
| A1 | `gmu_core_probe()` `kgsl_gmu_core.c:46` | 其他(框架) | GMU DT 节点 `qcom,gpu-gmu` | 有 `ADRENO_GPMU` 特性则置 `BIT(GMU_GPMU)`；按 compatible 选 `gmu_ops`（type=CM3） | 先于 A2 | — | `kgsl_gmu_core.c:52-64`；subtypes `:21` |
| A2 | `gmu_probe()` `kgsl_gmu.c:1291` | 其他 | — | 只做资源获取与算法初始化；**注释明令禁止在 probe 里访问任何 GMU 寄存器** | 无 | — | `kgsl_gmu.c:1290-1291` |
| A3 | `gmu_regulators_probe()` `kgsl_gmu.c:1317`→`:1060` | regulator | `"vddcx"`→`gmu->cx_gdsc`；`"vdd"`→`gmu->gx_gdsc` | `devm_regulator_get()` 只取句柄，**不 enable**；未知名字 `-ENODEV` | 早于 A4（代码顺序 1317→1322） | — | `kgsl_gmu.c:1060-1092` |
| A4 | `gmu_clocks_probe()` `kgsl_gmu.c:1322`→`:992` | clk | GMU 节点 `clock-names` 全部（DT 顺序，≤7） | `devm_clk_get()` 只取句柄，**不 enable** | 晚于 A3 | — | `kgsl_gmu.c:992-1018`；`MAX_GMU_CLKS 7` `kgsl_gmu_core.h:24` |
| A5 | `gmu_iommu_init()` `kgsl_gmu.c:1327`→`:337` | 其他(IOMMU) | `gmu_user` / `gmu_kernel` 两个 CB | `of_platform_populate` + 逐 compatible 建 CB/domain，缺一即 `-EINVAL` | 早于 A7/B12（共享内存与 TCM 写） | — | `kgsl_gmu.c:337-367`；CB 名 `:62-65` |
| A6 | VMA 选择 `kgsl_gmu.c:1331` | 其他(地址映射) | `gmu_vma`（a650 family） | a650 family 用 16K ITCM / 16K DTCM 窗口 | 先于 A7 | — | `kgsl_gmu.c:52-60`、`:1331-1334` |
| A7 | `gmu_tcm_init()` `kgsl_gmu.c:1336`→`:1194` | 其他 | ITCM/DTCM memdesc | **只登记地址窗口，不分配内存** | 先于 A8 | — | `kgsl_gmu.c:1194-1209` |
| A8 | `gmu_reg_probe()` `kgsl_gmu.c:1341`→`:960` | 其他(MMIO) | `"kgsl_gmu_reg"` | 校验资源 + `devm_ioremap` GMU CSR；**只映射，不读写** | 先于 B3/B4 | — | `kgsl_gmu.c:960-990` |
| A9 | IRQ 申请 `kgsl_gmu.c:1350-1365` | 其他(IRQ) | `kgsl_hfi_irq`、`kgsl_gmu_irq` | `request_irq` 后立即 `disable_irq()`；注释：**不能用 `irq_disable`，因为它会写寄存器** | 必须早于 GMU 启动 | — | `kgsl_gmu.c:1349-1365`（注释 `:1362-1363`） |
| A10 | `gmu_gpu_bw_probe()` `kgsl_gmu.c:1379`→`:1020` | bus | `gmu->pcl`（GPU DDR 路径） | `msm_bus_scale_register_client()` 注册 bus 客户端 | 先于 A12 | — | `kgsl_gmu.c:1020-1038` |
| A11 | `gmu_cnoc_bw_probe()` `kgsl_gmu.c:1384`→`:1040` | bus | `gmu->ccl`（CNOC 路径） | 同上，注册 CNOC 客户端 | 先于 A12 | — | `kgsl_gmu.c:1040-1058` |
| A12 | `gmu_rpmh_init()` `kgsl_gmu.c:1389`→`:878` | rpmh | `gfx.lvl` / `cx.lvl` / `mx.lvl` | `cmd_db_read_aux_data` 取三轨 VLVL 表；`msm_bus_scale_query_tcs_cmd_all` 取 BW TCS 命令；构造 GX→MX、CX→MX 依赖表。**纯软件，不向 RPMh 投票** | 依赖 A10/A11 | — | `:878-907`；res id `:578-580`；读表 `:597-630`；依赖表 `:644-690` |
| A13 | `idle_level` 选择 `kgsl_gmu.c:1393-1403` | 其他(特性) | `GPU_HW_IFPC`（a650） | `MIN_VOLT > HW_NAP > IFPC > SPTP_PC > ACTIVE` 依次判定；a650 命中 IFPC | 决定 B23 是否执行 | — | `kgsl_gmu.c:1393-1403`；特性位 `adreno-gpulist.h:1224-1226`；枚举 `kgsl_gmu_core.h:80-86` |
| A14 | `gmu_acd_probe()` `kgsl_gmu.c:1405`→`:1255` | 其他(AOP mailbox) | AOP mbox | 仅 `ADRENO_ACD` 特性时建 AOP mailbox；**a650v1 无 ACD**，a650v2 有 | — | — | `:1263-1264`、`:1284`；特性 `adreno-gpulist.h:1224-1226` vs `:1252-1255` |

### 表 B — GMU 冷启动上电（真正的"能访问/能启动"链路）

| 序号 | 阶段/函数+文件:行 | 类别 | 对象名 | 动作 | 依赖关系 | 延时/超时 | 依据 |
|---|---|---|---|---|---|---|---|
| B1 | `gmu_core_start()` `kgsl_gmu_core.c:123` ← `kgsl_pwrctrl_enable()` `kgsl_pwrctrl.c:2617` / `_aware()` `kgsl_pwrctrl.c:2809` | 其他(入口) | — | GMU 使能后走 `gmu_core_start`，**跳过** pwrrail/clk/regulator 老路径 | 入口 | — | `kgsl_pwrctrl.c:2616-2621`、`:2805-2810` |
| B2 | `gmu_enable_gdsc()` `kgsl_gmu.c:1609`→`:1465` | gdsc（经 regulator 接口） | `"vddcx"` → `cx_gdsc` | `regulator_enable(cx_gdsc)` | **必须在 B3 之前**（代码顺序 1609→1610） | — | `kgsl_gmu.c:1465-1478`；CX/GX 语义 `kgsl_gmu.h:162-165` |
| B3 | `gmu_enable_clks()` `kgsl_gmu.c:1610`→`:1417` | clk | `gmu->clks[0]`（先定频）→ `clks[0..n]`（DT 顺序逐个开） | `clk_set_rate(clks[0], GMU_FREQUENCY)`；循环 `clk_prepare_enable(clks[j])`；成功后置 `GMU_CLK_ON` | 依赖 B2；是 B4 及之后所有 GMU 寄存器访问的前提 | 频率 200 MHz | `kgsl_gmu.c:1417-1445`；`GMU_FREQUENCY 200000000` `kgsl_gmu.h:12` |
| B4 | `gmu_dev_ops->irq_enable` `kgsl_gmu.c:1611` → `a6xx_gmu_irq_enable()` `adreno_a6xx_gmu.c:664` → `adreno_gmu_clear_and_unmask_irqs()` `adreno.c:3388` | 其他(IRQ + GMU 寄存器) | `GMU_GMU2HOST_INTR_CLR/MASK`、`GMU_AO_HOST_INTERRUPT_CLR/MASK` | 清 pending、解掩码、`enable_irq()` 两路 | **依赖 B2+B3**（此处已在写 GMU 寄存器） | — | `adreno_a6xx_gmu.c:664-675`；`adreno.c:3388-3403` |
| B5 | `msm_bus_scale_client_update_request(gmu->pcl, bus_min)` `kgsl_gmu.c:1614-1615` | bus | `gmu->pcl` | 投票 `pwrlevels[default].bus_min`（注释：给 GMU 初始化用的最小 DDR BW） | 在 B6 之前 | — | `kgsl_gmu.c:1613-1618` |
| B6 | `rpmh_gpu_pwrctrl(device, GMU_FW_START, GMU_COLD_BOOT, 0)` `kgsl_gmu.c:1620` → `a6xx_gmu_rpmh_gpu_pwrctrl()` `adreno_a6xx_gmu.c:1353` | 其他(分发) | — | 分发到 `a6xx_gmu_fw_start(device, GMU_COLD_BOOT)` | — | — | `adreno_a6xx_gmu.c:1353-1366` |
| B7 | `a6xx_gmu_fw_start()` `adreno_a6xx_gmu.c:1048`：FAL10 veto | 其他(寄存器) | `A6XX_GPU_GMU_CX_GMU_CX_FAL_INTF` | `write 0x1` | 仅 `a6xx_core->veto_fal10`；a650 与 a650v2 都是 `true` | — | `adreno_a6xx_gmu.c:1058-1060`；`adreno-gpulist.h:1242`、`:1271` |
| B8 | 同上：TCM retention | 其他(寄存器) | `A6XX_GMU_GENERAL_7` | `write 1`（注释 "Turn on TCM retention"） | GMU_COLD_BOOT 分支 | — | `adreno_a6xx_gmu.c:1063-1065` |
| B9 | 同上：`GMU_BOOT_INIT_DONE` 判定 | rpmh（分支） | `device->gmu_core.flags` bit0 | `test_and_set_bit()`：返回 0（首次）→ B10；返回非 0（之后）→ B11 | 决定"首次/之后"的分叉点 | — | `adreno_a6xx_gmu.c:1067-1071`；bit 定义 `kgsl_gmu_core.h:39` |
| B10 | `_load_gmu_rpmh_ucode()` `adreno_a6xx_gmu.c:1069`→`:284`（= `a6xx_load_rsc_ucode`:70 + `a6xx_load_pdc_ucode`:114） | rpmh(RSC/PDC ucode) | a650：`adreno_dev->rscc_virt`；其它 a6xx：`reg_virt+0x23000`；PDC `kgsl_gmu_pdc_cfg`/`_seq` | 写 RSC SEQ MEM（a650 序列 `0xEAAAE5A0…`）、PDC TCS1/TCS3 命令表、`PDC_GPU_ENABLE_PDC=0x80000001`，`wmb()` 收尾 | **仅首次冷启动**；执行时 B2+B3 已成立 | — | `adreno_a6xx_gmu.c:70-112`、`:114-282`、`:284-288`；RSC 映射 `adreno.c:1315-1332` |
| B11 | `a6xx_rpmh_power_on_gpu()` `adreno_a6xx_gmu.c:1071`→`:432` | rpmh(RSC) | `A6XX_GMU_RSCC_CONTROL_REQ` | `write BIT(1)` → `wmb()` → poll `RSCC_CONTROL_ACK BIT(1)` → poll `RSCC_SEQ_BUSY_DRV0==0` → 回写 0 → 清 `GMU_RSCC_SLEEP_SEQ_DONE` → `POWER_COUNTER_ENABLE=1` | **仅当 `GMU_RSCC_SLEEP_SEQ_DONE` 已置位**（即之前走过 slumber）；否则直接返回 0 | `GPU_START_TIMEOUT=100 ms` | `adreno_a6xx_gmu.c:432-481`；超时宏 `:290-295` |
| B12 | `load_gmu_fw()` `adreno_a6xx_gmu.c:1077`→`:540` | 其他(TCM 写入 / AHB) | ITCM/DTCM | 解析 fw 块 → `gmu_core_blkwrite()` 写 TCM（注释 "Load GMU image via AHB bus"）→ `wmb()` | `gmu->load_mode==TCM_BOOT`（`kgsl_gmu.c:1312` 固定赋 TCM_BOOT）；每次 cold-boot 分支都执行 | — | `adreno_a6xx_gmu.c:1075-1084`、`:540-591` |
| B13 | 同上：清启动结果 / 启动配置 | 其他(寄存器) | `A6XX_GMU_CM3_FW_INIT_RESULT`、`A6XX_GMU_CM3_BOOT_CONFIG` | `write 0`；`write gmu->load_mode` | — | — | `adreno_a6xx_gmu.c:1095-1097` |
| B14 | 同上：HFI 队列 | 其他(寄存器) | `A6XX_GMU_HFI_QTBL_ADDR`、`A6XX_GMU_HFI_QTBL_INFO` | `write hfi_mem->gmuaddr`；`write 1` | 依赖 A5/A7（共享内存已映射） | — | `adreno_a6xx_gmu.c:1099-1101` |
| B15 | 同上：AHB fence | 其他(寄存器) | `A6XX_GMU_AHB_FENCE_RANGE_0` | `write GMU_FENCE_RANGE_MASK` | — | — | `adreno_a6xx_gmu.c:1103-1104` |
| B16 | 同上：CM3 复位值 | 其他(寄存器) | `A6XX_GMU_CM3_CFG` | `write 0x4052`（注释：必须让 CM3 处于复位值，否则会直接进 NMI） | 必须在 B21 之前 | — | `adreno_a6xx_gmu.c:1106-1111` |
| B17 | 同上：chipid | 其他(寄存器) | `A6XX_GMU_HFI_SFR_ADDR` | `write` 压缩后的 chipid（minor<<12 \| patch<<8） | 注释："must happen before starting GMU" | — | `adreno_a6xx_gmu.c:1113-1126` |
| B18 | 同上：日志信息 | 其他(寄存器) | `A6XX_GPU_GMU_CX_GMU_PWR_COL_CP_MSG` | `write` 日志基址+大小（4K 单位-1） | — | — | `adreno_a6xx_gmu.c:1128-1132` |
| B19 | `a6xx_gmu_power_config()` `adreno_a6xx_gmu.c:1135`→`:311` | 其他(寄存器)/rpmh | `SYS_BUS_CONFIG`/`ICACHE_CONFIG`/`DCACHE_CONFIG`=1；`PWR_COL_INTER_FRAME_CTRL=0x9C40400`；按 `idle_level` 逐级 fall-through 配置；`A6XX_GMU_RPMH_CTRL \|= RPMH_ENABLE_MASK` | 使能 GMU 低功耗模式与 RPMh 客户端 | a650 `idle_level=IFPC` → 走 IFPC 分支；`ADRENO_RPMH` 有 → 最后置 RPMH_ENABLE_MASK | 主滞回 0x1680 XO（300 µs）/短滞回 0xA（0.5 µs），`GMU_PWR_COL_HYST 0x000A1680` | `adreno_a6xx_gmu.c:311-357`、`:297-304`；`RPMH_ENABLE_MASK` `kgsl_gmu.h:47-52` |
| B20 | `load_gmu_version_info()` `adreno_a6xx_gmu.c:1138`→`:1026` | 其他(寄存器读) | `A6XX_GMU_CM3_DTCM_START + 0xFF8..0xFFC` | 读 core/core_dev/pwr/pwr_dev/hfi 版本（注释：版本在 DTCM 固定偏移） | 在 `a6xx_gmu_start` 之前 | — | `adreno_a6xx_gmu.c:1026-1041`、`:1137-1138` |
| B21 | `a6xx_gmu_start()` `adreno_a6xx_gmu.c:1140`→`:363` | 其他(寄存器)/bus | `A6XX_GBIF_HALT`（若 `has_gbif`）、`A6XX_GMU_CM3_SYSRESET`、`A6XX_GMU_CM3_FW_INIT_RESULT` | 先 `GBIF_HALT=0x0` 清残留 halt → 写日志 wptr → `CM3_SYSRESET=0` 出复位 → `wmb()` → poll `FW_INIT_RESULT`（legacy 核 `0xBABEFACE`，否则 `0x100`/mask `0x1FF`）；失败时读 DTCM `0x3fdc` 面包屑 | **依赖 B2/B3/B4/B16/B17**；这是"GMU 真正开始跑"的点 | `GMU_START_TIMEOUT=100 ms` | `adreno_a6xx_gmu.c:363-408`；GBIF 分支 `:375-381`；`has_gbif` `adreno.h:1800-1806` |
| B22 | `a6xx_gmu_gfx_rail_on()` `adreno_a6xx_gmu.c:1144`→`:875` | rpmh | `A6XX_GMU_BOOT_SLUMBER_OPTION`、`A6XX_GMU_GX_VOTE_IDX`、`A6XX_GMU_MX_VOTE_IDX` | 写 OOB_BOOT_OPTION / GX / MX 索引 → `oob_set(oob_boot_slumber)` | 仅当 `ADRENO_QUIRK_HFI_USE_REG`；该 quirk 来自 DT `qcom,gpu-quirk-hfi-use-reg`（`adreno.c:794`），**kona DT 不在快照内 → a650 是否置位未体现** | `GPU_START_TIMEOUT=100 ms` | `adreno_a6xx_gmu.c:875-890`、`:1144-1150` |
| B23 | `a6xx_gmu_sptprac_enable()` `adreno_a6xx_gmu.c:1152`→`:766` | 其他(gdsc/寄存器) | `A6XX_GMU_GX_SPTPRAC_POWER_CONTROL`、`A6XX_GMU_SPTPRAC_PWR_CLK_STATUS` | 写 `SPTPRAC_POWERON_CTRL_MASK(0x00778000)` + poll BIT(3) | 门限：`gmu->idle_level < GPU_HW_SPTP_PC` **且** `adreno_has_sptprac_gdsc()`。**a650 两条都不满足 → 不执行**（见 §2） | `SPTPRAC_CTRL_TIMEOUT=10 ms` | `adreno_a6xx_gmu.c:766-788`、`:1152-1156`、`:755-759`；`adreno.h:1792-1798` |
| B24 | `a6xx_gmu_hfi_start()` `adreno_a6xx_gmu.c:1158`→`:414` | 其他(寄存器) | `A6XX_GMU_HFI_CTRL_INIT`、`A6XX_GMU_HFI_CTRL_STATUS` | `write 1` + poll BIT(0) | 依赖 B21（GMU 已跑） | `GMU_START_TIMEOUT=100 ms` | `adreno_a6xx_gmu.c:414-430` |
| B25 | `hfi_start()` `kgsl_gmu.c:1625` → `kgsl_hfi.c:695` | 其他(HFI 协议) | HFI 队列 | 队列索引纠偏 → 版本校验 → DCVS 表 → BW 表 → feature（ECP/ACD/LM）→ `H2F_MSG_START` | `GMU_HFI_ON` 已置位则直接返回 0 | — | `kgsl_hfi.c:695-760`（`:704-705` 短路、`:721-726` legacy、`:728-741`、`:748-760`） |
| B25 | `hfi_start()` `kgsl_gmu.c:1625` → `kgsl_hfi.c:695` | 其他(HFI 协议) | HFI 队列 | 队列索引纠偏 → 版本校验 → DCVS 表 → BW 表 → HFI≥2：feature（ECP/ACD/LM）+ `hfi_send_core_fw_start`；HFI<2 且 HFI_USE_REG：`hfi_send_test` → 最后置 `GMU_HFI_ON` | `GMU_HFI_ON` 已置位则直接返回 0 | — | `kgsl_hfi.c:695-776`（`:704-705` 短路、`:721-726` legacy `hfi_send_gmu_init`、`:728-741` 版本/DCVS/BW、`:748-773` feature、`:774` 置位） |
| B27 | `msm_bus_scale_client_update_request(gmu->pcl, 0)` `kgsl_gmu.c:1634` | bus | `gmu->pcl` | 撤掉 B5 的临时高 BW 投票 | 在 B26 之后 | — | `kgsl_gmu.c:1633-1634` |

### 表 C — GPU(GX) 上电与关机（GMU 已跑之后的 GX 侧）

| 序号 | 阶段/函数+文件:行 | 类别 | 对象名 | 动作 | 依赖关系 | 延时/超时 | 依据 |
|---|---|---|---|---|---|---|---|
| C1 | `_adreno_start()` `adreno.c:2075`：配置路径高 BW | bus | `device->pwrctrl.gpu_cfg` | `msm_bus_scale_client_update_request(KGSL_GPU_CFG_PATH_HIGH)`（注释：给 FW 加载/唤醒降 AHB 延迟） | 在进 AWARE 之前 | — | `adreno.c:2097-2103`；常量 `kgsl_pwrctrl.h:22-24` |
| C2 | `kgsl_pwrctrl_change_state(KGSL_STATE_AWARE)` `adreno.c:2106` | 其他(状态机) | — | INIT/SLUMBER → `kgsl_pwrctrl_enable()`（即表 B）；RESET → `gmu_core_start()` | — | — | `kgsl_pwrctrl.c:2799-2824` |
| C3 | AWARE→ACTIVE `kgsl_pwrctrl.c:2771-2777` | clk(选项) | `clk_set_options` | 逐个 clk 调 `ftbl->clk_set_options(..., true)`；a6xx 实现：`on=true` 时 `core_clk` 置 `RETAIN_PERIPH/RETAIN_MEM`、`mem_iface_clk` 置 `NORETAIN_*`；`on=false` 时 `core_clk` 清 `RETAIN_*` | — | — | `kgsl_pwrctrl.c:2771-2777`；`adreno_a6xx.c:2690-2704` |
| C4 | `adreno_deassert_gbif_halt()` `adreno.c:2130`→`:1840` | bus(GBIF) | `ADRENO_REG_GBIF_HALT`、`ADRENO_REG_RBBM_GBIF_HALT` | 写 `0x0` 解除 halt（注释：adreno_stop 里 assert 过，防唤醒失败） | GMU 使能时不写 RBBM 那一路 | — | `adreno.c:2120-2130`、`adreno.h:1840-1854` |
| C5 | `kgsl_mmu_start()` `adreno.c:2142` | 其他(MMU) | SMMU/页表 | 启动 MMU | 在 OOB 之前 | — | `adreno.c:2142-2144` |
| C6 | `gmu_core_dev_oob_set(device, oob_gpu)` `adreno.c:2147` → `a6xx_gmu_oob_set()` `adreno_a6xx_gmu.c:598` | 其他(OOB) | `A6XX_GMU_HOST2GMU_INTR_SET` / `GMU2HOST_INTR_INFO` | a6xx（非 a630/a615）：`set=BIT(30-req*2)`、`check=BIT(31-req)`；写 set 后 poll check，再写 CLR | **依赖 GMU 已启动**（表 B） | `GPU_START_TIMEOUT=100 ms` | `adreno_a6xx_gmu.c:598-636` |
| C7 | `gmu_core_dev_hfi_start_msg()` `adreno.c:2153` → `a6xx_gmu_hfi_start_msg()` `adreno_a6xx_gmu.c:690` | 其他(HFI) | `H2F_MSG_START` | 非 HFI_USE_REG quirk 时发 `H2F_MSG_START` | 依赖 C6 | — | `adreno_a6xx_gmu.c:690-706` |
| C8 | `gpudev->start(adreno_dev)` `adreno.c:2285` → `a6xx_start()` `adreno_a6xx.c:413` | 其他(GPU 寄存器) | VBIF 表、hwcg、UCHE、CP、perfctr 等 | 写 GPU（GX）寄存器；此时 GX 由 GMU 上电 | **依赖 C6**（GX 已开） | — | `adreno.c:2284-2285`；`adreno_a6xx.c:413-...`（GBIF QSB 表 `adreno-gpulist.h:1007-1013`） |
| C9 | `gmu_suspend()` `kgsl_gmu.c:1518` | 关电路径（参照） | — | `irq_disable` → `hfi_stop` → `rpmh_gpu_pwrctrl(GMU_SUSPEND)` → `gmu_disable_clks` → (`QUIRK_CX_GDSC` 时 `cx_gdsc set_mode(IDLE)`) → `gmu_disable_gdsc` → (`set_mode(NORMAL)`) | 若 `GMU_CLK_ON` 未置位直接返回 0 | CX GDSC off 轮询 `CX_GDSC_TIMEOUT=5000 ms` | `kgsl_gmu.c:1518-1549`、`:1480-1516` |
| C10 | `a6xx_gmu_suspend()` `adreno_a6xx_gmu.c:1228` | 关电路径（参照） | SPTPRAC / RPMh votes / AHB fence / CM3 reset / GBIF / **GX GDSC** | `sptprac_disable` → `a6xx_complete_rpmh_votes`（等 TCS0-3 状态 BIT(0)，各 1 ms）→ fence → `CM3_SYSRESET=1` → `adreno_smmu_resume`（GBIF GX/CX halt）→ `gx_gdsc` 先 enable 再 disable 以强制关断 | 注释：假定 GX HS 只由 GMU 控制 | `udelay(100)`；`GPU_RESET_TIMEOUT=1 ms` | `adreno_a6xx_gmu.c:1228-1289`、`:739-753`、`:290-295`；`adreno.c:1797-1810` |
| C11 | `gmu_stop()` `kgsl_gmu.c:1693` | 关电路径（参照） | — | 等最低 idle → `GMU_NOTIFY_SLUMBER` → `wait_for_gmu_idle` → `irq_disable`/`hfi_stop` → `GMU_FW_STOP`（→`a6xx_rpmh_power_off_gpu`，置 `GMU_RSCC_SLEEP_SEQ_DONE`）→ `gmu_disable_clks` → `gmu_disable_gdsc` → `pcl=0` | 若 `GMU_CLK_ON` 未置位直接返回 | CX GDSC 5 s | `kgsl_gmu.c:1693-1740`；`adreno_a6xx_gmu.c:483-522` |

---

## 2. §GMU 寄存器访问的前置条件

### 2.1 直接回答

| 问题 | 结论 | 证据 |
|---|---|---|
| 源码是否明说「访问 GMU 寄存器前必须开 iface_clk / AHB 时钟」？ | **源码未明说**。`drivers/gpu/msm/`（Adreno/KGSL）内没有任何注释或断言把 `iface_clk`/`ahb_clk` 与 GMU 寄存器访问绑定。 | 反证：`kgsl_pwrctrl.c:36-55` 的 `clocks[]` 里确实有 `iface_clk`(`:39`)、`gmu_clk`(`:51`)、`ahb_clk`(`:52`)，但 `kgsl_pwrctrl_clk()` 在 GMU 使能时**整体早退**（`kgsl_pwrctrl.c:1715-1716`），这些名字对 GMU 路径不生效；GMU 路径用的是 GMU 节点自己的 `clock-names`（`kgsl_gmu.c:992-1018`），而 kona GMU DT 不在快照内。另外：全 `drivers/gpu/` 内唯一相近的断言在 **eDP 显示**驱动（`drm/msm/edp/edp_ctrl.c:205` 注释 `/* ahb_clk should be enabled first */`），**与 GMU 无关，不可套用** |
| 源码是否明说「访问 GMU 寄存器前必须开 CX GDSC」？ | **源码未明说**（没有 must / before accessing 之类的断言）。只有定义性描述 + 调用顺序两条间接证据。 | 定义：`kgsl_gmu.h:162-165` —— `cx_gdsc` 是「CX headswitch that controls power of GMU and subsystem peripherals」，`gx_gdsc` 是「GX headswitch that controls power of GPU subsystem」，`clks` 是「GPU subsystem clocks required for GMU functionality」。顺序：`kgsl_gmu.c:1609-1610`（先 `gmu_enable_gdsc` 后 `gmu_enable_clks`），且第一次 GMU 寄存器写发生在 `kgsl_gmu.c:1611`（见 2.2） |
| 源码是否明说「probe 阶段不许碰 GMU 寄存器」？ | **明确说了**。 | `kgsl_gmu.c:1290`：`/* Do not access any GMU registers in GMU probe function */`，紧接 `gmu_probe()`（`:1291`） |
| 源码是否明说「GMU 没启动就不要开 GMU 中断」？ | **明确说了**。 | `kgsl_gmu.c:1362-1363`：`/* Don't enable GMU interrupts until GMU started */` / `/* We cannot use irq_disable because it writes registers */`，随后 `:1364-1365` 对两路 IRQ 做 `disable_irq()` |

### 2.2 代码可证的「第一次 GMU 寄存器访问」位置

`gmu_start()` 的三个连续动作（`kgsl_gmu.c:1594-1611`）：

```
1609  gmu_enable_gdsc(gmu);            /* regulator_enable(cx_gdsc) */
1610  gmu_enable_clks(device);          /* clk_set_rate + clk_prepare_enable */
1611  gmu_dev_ops->irq_enable(device);  /* ← 这里开始写 GMU 寄存器 */
```

`irq_enable` = `a6xx_gmu_irq_enable()`（`adreno_a6xx_gmu.c:664`）→ `adreno_gmu_clear_and_unmask_irqs()`（`adreno.c:3388`），后者用 `adreno_write_gmureg()` 写：

- `ADRENO_REG_GMU_GMU2HOST_INTR_CLR`（`adreno.c:3394`）
- `ADRENO_REG_GMU_AO_HOST_INTERRUPT_CLR`（`adreno.c:3396`）
- `ADRENO_REG_GMU_GMU2HOST_INTR_MASK`（`adreno.c:3400`）
- `ADRENO_REG_GMU_AO_HOST_INTERRUPT_MASK`（`adreno.c:3402`）

**按代码顺序，GMU 寄存器的可访问性前置条件是：`cx_gdsc` 已 enable + GMU 时钟已 prepare_enable。** 这是**顺序证据**，不是源码里的文字断言——注意区分。

### 2.3 源码为什么「不需要」显式检查

- `gmu_core_regread()`/`gmu_core_regwrite()`/`gmu_core_blkwrite()` 只做偏移越界检查（`WARN(!gmu_core_is_register_offset(...))`），**没有任何时钟/电源/状态位检查**：`kgsl_gmu_core.c:199-255`。
- `kgsl_pre_hwaccess()` 的「无电源访问寄存器会 fatal timeout」告警**明确把 GMU 目标排除在外**：`kgsl_pwrctrl.c:2591-2596`（注释原文："A register access without device power will cause a fatal timeout. This is not valid for targets with a GMU."）。
- 代替检查的是**状态位早退**：`gmu_suspend()` 在 `!test_bit(GMU_CLK_ON, ...)` 时直接返回 0（`kgsl_gmu.c:1524-1525`）；`gmu_stop()` 同样（`kgsl_gmu.c:1699-1700`）。这两个位由 `gmu_enable_clks()` 置位（`:1443`）、`gmu_disable_clks()` 清除（`:1460`）。

### 2.4 非 GMU 目标的老路径（对照，避免误用）

当 `gmu_core_gpmu_isenabled()==false` 时走另一套顺序，**与 GMU 路径互斥**：

- `kgsl_pwrctrl_enable()`：`kgsl_pwrctrl_pwrrail(ON)` → `kgsl_pwrctrl_clk(ON)` → `kgsl_pwrctrl_axi(ON)` → `ftbl->regulator_enable`（`kgsl_pwrctrl.c:2624-2630`，注释 "Order pwrrail/clk sequence based upon platform"）。
- `kgsl_pwrctrl_clk()` 把 `grp_clks[]` 从高索引到低索引（`KGSL_MAX_CLKS-1` → 1）逐个 `clk_prepare_enable`（`kgsl_pwrctrl.c:1773-1775`），索引 0（`src_clk`）不动；关闭顺序反向（`:1732-1738`）。
- `kgsl_pwrctrl_pwrrail()` 在 GMU 使能时直接返回 0（`:1892-1893`），`kgsl_pwrctrl_clk()` 在 GMU 使能时直接 return（`:1715-1716`）——即 **GMU 目标完全不走 `clocks[]`/`regulators[]` 老路径**。

> 对 a650（`ADRENO_GPMU` 置位）来说，真正生效的是表 B；`clocks[]` 白名单只在无 GMU 的旧目标上生效。移植时不要照着 `clocks[]` 去点 `iface_clk` 然后指望 GMU 能工作。

## 3. §a650 专属：clk / regulator / GDSC 表与特性位

### 3.1 先给出结论（避免去找不存在的表）

`adreno-gpulist.h` 里的 a650 条目**没有** clk 表、regulator 表、GDSC 表。`struct adreno_gpu_core`（`adreno.h:385-393`）只有：`gpurev / core / major / minor / patchid / features / gpudev / gmem_size / busy_mask / bus_width`。

本快照中 a650 的两个 core 定义：

| 条目 | 行 | REV | `features` |
|---|---|---|---|
| `adreno_gpu_core_a650` | `adreno-gpulist.h:1221-1247` | `ADRENO_REV_A650, 6,5,0,0` | `ADRENO_64BIT \| ADRENO_RPMH \| ADRENO_GPMU \| ADRENO_IOCOHERENT \| ADRENO_CONTENT_PROTECTION \| ADRENO_IFPC \| ADRENO_APRIV` |
| `adreno_gpu_core_a650v2` | `adreno-gpulist.h:1249-1276` | `ADRENO_REV_A650, 6,5,0,ANY_ID` | 上面 **再加** `ADRENO_PREEMPTION \| ADRENO_ACD \| ADRENO_LM` |

两者共有且**必须注意的“没有”**：

- **无 `ADRENO_SPTP_PC`、无 `ADRENO_HW_NAP`、无 `ADRENO_MIN_VOLT`** → `gmu_probe()` 的特性判定链（`kgsl_gmu.c:1393-1403`）对 a650 落到 `GPU_HW_IFPC`（枚举值 3，`kgsl_gmu_core.h:82`）。
- 由此 `a6xx_gmu_fw_start()` 的 `if (gmu->idle_level < GPU_HW_SPTP_PC)`（`adreno_a6xx_gmu.c:1152`）对 a650 **为假** → `a6xx_gmu_sptprac_enable()` 不会被调用；即使被调用，函数内部还有第二道门 `!adreno_has_sptprac_gdsc()` 会 return 0（`adreno_a6xx_gmu.c:771-773`）。

其它 a650 专属字段（都在同一个结构体里）：`gmu_major=2`、`gmu_minor=0`（`:1233-1234` / `:1262-1263`）、`gmufw_name="a650_gmu.bin"`（`:1236` / `:1265`）、`sqefw_name="a650_sqe.fw"`、`zap_name="a650_zap"`、`veto_fal10=true`、`pdc_in_aop=true`（`:1242-1243` / `:1271-1272`）、`gmem_size=SZ_1M+SZ_128K`、`prim_fifo_threshold=0x00300000`、`protected_regs=a620_protected_regs`、`disable_tseskip=true`。

### 3.2 关于「has_gx / has_gbif / has_cx_gdsc」这类特性位

**源码里没有 `has_gx`、也没有 `has_cx_gdsc` 这样的名字**（在 `drivers/gpu/msm/*.c|*.h` 全量 grep 零命中）。现有的是两个内联函数，且都**不是** `features` 位：

| 判定 | 定义 | a650 的结果 | 用处 |
|---|---|---|---|
| `adreno_has_gbif()` | `adreno.h:1800-1806`：`!a6xx \|\| a630` 时 false，其余 true | **true**（a650 是 a6xx 且不是 a630） | `a6xx_gmu_start()` 清 `A6XX_GBIF_HALT`（`adreno_a6xx_gmu.c:380-381`）；`adreno_clear_pending_transactions()` 走 GBIF 分支（`adreno.c:1822`） |
| `adreno_has_sptprac_gdsc()` | `adreno.h:1792-1798`：仅 a630 / a615 family 为 true | **false** | 决定 `a6xx_gmu_sptprac_enable/disable()` 是否干活 |
| 「有没有 GX/CX GDSC」 | **无特性位/无函数**，完全由 **DT 里有没有 `"vdd"` / `"vddcx"`** 决定（`kgsl_gmu.c:1069-1084`）；CX 的特殊行为另由 DT quirk `qcom,gpu-quirk-cx-gdsc` 控制（`adreno.c:799` → 使用点 `kgsl_gmu.c:1536-1542`、`adreno_a6xx_gmu.c:845-846`） | **未体现**（kona DT 不在快照内） | — |

### 3.3 clk 表

| 表 | 位置 | 内容/顺序 | 上限 |
|---|---|---|---|
| **GMU 时钟**（a650 实际使用） | 运行时从 GMU DT 节点读：`kgsl_gmu.c:992-1018` | **DT `clock-names` 的原顺序**，逐项 `devm_clk_get` 存入 `gmu->clks[]` | `MAX_GMU_CLKS=7`（`kgsl_gmu_core.h:24`） |
| GPU 时钟（仅非 GMU 目标生效） | 静态白名单 `clocks[]`，`kgsl_pwrctrl.c:36-55` | 序号 1..18（对应数组索引 0..17）：1 `src_clk` 2 `core_clk` 3 `iface_clk` 4 `mem_clk` 5 `mem_iface_clk` 6 `alt_mem_iface_clk` 7 `rbbmtimer_clk` 8 `gtcu_clk` 9 `gtbu_clk` 10 `gtcu_iface_clk` 11 `alwayson_clk` 12 `isense_clk` 13 `rbcpr_clk` 14 `iref_clk` 15 `gmu_clk` 16 `ahb_clk` 17 `smmu_vote` 18 `apb_pclk` | `KGSL_MAX_CLKS=18`（`kgsl_pwrctrl.h:26`） |

**开时钟的动作与频率**：`gmu_enable_clks()` 先对 `gmu->clks[0]` 调 `clk_set_rate(…, GMU_FREQUENCY)`（200 MHz，`kgsl_gmu.h:12`），再从 `j=0` 开始按序 `clk_prepare_enable`（`kgsl_gmu.c:1425-1441`）。`clks[0]` 是 DT `clock-names` 的第 0 项——**哪一个是 GMU 主时钟取决于 DT，快照未包含**。

**「是否有 always_on」**：

- clk 侧：`clocks[]` 里有一个**名字**叫 `alwayson_clk` 的条目（`kgsl_pwrctrl.c:47`，索引 10），它是普通可开关时钟，没有 `always_on` 标志位；且 GMU 路径不遍历该表。
- GDSC 侧：**有** `ALWAYS_ON` 标志位 `BIT(6)`（`drivers/clk/qcom/gdsc.h:59`），但 kona GPU 的 GDSC 实例定义不在快照内，**a650 的 cx/gx GDSC 是否置 `ALWAYS_ON` 未体现**。

### 3.4 regulator 表

| 表 | 位置 | 内容/顺序 | 上限 |
|---|---|---|---|
| **GMU 稳压器**（a650 实际使用） | `kgsl_gmu.c:1060-1092` | 只接受 `"vddcx"`（→`cx_gdsc`）和 `"vdd"`（→`gx_gdsc`），**顺序无关**（逐名 strcmp 分派）；其它名字 → `dev_err("dt: Unknown GMU regulator: %s")` + `-ENODEV` | 无数组，2 个指针（`kgsl_gmu.h:198-199`） |
| GPU 稳压器（仅非 GMU 目标生效） | `kgsl_pwrctrl.c:2039-2066`（有 `regulator-names` 时）/ `:2024-2037`（legacy 回退） | 按 DT `regulator-names` 顺序填入 `pwr->regulators[index]`；legacy 回退是 `"vdd"` → 若 DT 有 `vddcx-supply` 属性再加 `"vddcx"` | `KGSL_MAX_REGULATORS=2`（`kgsl_pwrctrl.h:27`） |

**电压设置**：全 `drivers/gpu/msm/` 内 **没有任何 `regulator_set_voltage()` 调用**（grep 零命中）。唯一的 `regulator_set_mode()` 是 CX GDSC 在 suspend 时切 `REGULATOR_MODE_IDLE`/`REGULATOR_MODE_NORMAL`（`kgsl_gmu.c:1537`、`:1542`）。电压由 GMU 通过 RPMh ARC 投票设置（见 §4），CPU 侧只给 VLVL 索引。

### 3.5 GDSC 表

| 事实 | 证据 |
|---|---|
| 驱动里**没有** a650 的 GDSC 静态表 | `adreno-gpulist.h` 全文无 `gdsc` 字样；`struct adreno_gpu_core` 无此字段（`adreno.h:385-393`） |
| `gpucc-kona.c` **没有** GDSC 实例 | `drivers/clk/qcom/gpucc-kona.c` 共 471 行，grep `gdsc\|GDSC` 零命中 |
| kona 的 GDSC 由 DT 实例化 | `drivers/clk/qcom/gdsc-regulator.c:998` 的 `of_match`：`{ .compatible = "qcom,gdsc" }`；startup 时 `of_get_regulator_init_data(dev, dev->of_node, ...)`（`:657`）、可选 `parent-supply`（`:661`） |
| 对照：不是所有平台都这样 | msm8996 是在 clock 驱动里内建 GDSC 的（`mmcc-msm8996.c:3066` `gpu_gx_gdsc`，`:3268` 注册），kona 不是 |
| 所以 a650 的 `cx_gdsc`/`gx_gdsc` **具体实例名、reg 基址、flag 组合（VOTABLE/HW_CTRL/CLAMP_IO/ALWAYS_ON…）** | **未体现**（依赖不在快照内的 kona GPU/GMU DT） |

## 4. §RPMh / RSC

### 4.1 命名澄清（重要）

本快照 **没有 `a6xx_gmu_rpmh_init()` 这个函数**（`grep -rn a6xx_gmu_rpmh_init` 全树零命中）。对应的职责被拆成两处：

| 真实函数 | 位置 | 职责 |
|---|---|---|
| `gmu_rpmh_init()` | `kgsl_gmu.c:878-907` | **probe 期**构表：bus TCS 命令 + `gfx.lvl`/`cx.lvl`/`mx.lvl` 三轨 VLVL 表 + GX→MX / CX→MX 依赖表。纯内存操作，不下任何硬件投票 |
| `_load_gmu_rpmh_ucode()` | `adreno_a6xx_gmu.c:284-288` | **冷启动期**写 ucode：`a6xx_load_rsc_ucode()`（`:70`）+ `a6xx_load_pdc_ucode()`（`:114`） |

调用链：`gmu_probe()` → `gmu_rpmh_init()`（`kgsl_gmu.c:1388-1391`，注释 "Populates RPMh configurations"）→ 后续每次 GMU 启动 → `a6xx_gmu_fw_start()` → 首次调 `_load_gmu_rpmh_ucode()`（`adreno_a6xx_gmu.c:1069`）。

### 4.2 调用条件：`GMU_BOOT_INIT_DONE`

`GMU_BOOT_INIT_DONE` 是 `enum gmu_core_flags` 的第 0 位（`kgsl_gmu_core.h:38-39`）。**全树只有 1 处读它、1 处置它**：

```c
/* adreno_a6xx_gmu.c:1062-1073 */
switch (boot_state) {
case GMU_COLD_BOOT:
        gmu_core_regwrite(device, A6XX_GMU_GENERAL_7, 1);   /* TCM retention */
        if (!test_and_set_bit(GMU_BOOT_INIT_DONE, &device->gmu_core.flags))
                ret = _load_gmu_rpmh_ucode(device);        /* 首次：写 RSC/PDC ucode */
        else
                ret = a6xx_rpmh_power_on_gpu(device);      /* 之后：只走 RSC 唤醒序列 */
```

- **它只在 `GMU_COLD_BOOT` 分支内被判断**；`GMU_WARM_BOOT` 分支（`:1086-1090`）只调 `a6xx_rpmh_power_on_gpu()`，不涉及这个位。
- **它在本快照里从不被主动清除**：`gmu_stop()`（`kgsl_gmu.c:1693`）和 `gmu_suspend()`（`:1518`）都不清；唯一的清零点是 `gmu_remove()` 里的 `device->gmu_core.flags = 0`（`kgsl_gmu.c:1798`）。所以语义是：**"本设备实例自从 probe 以来是否已经写过一次 RSC/PDC ucode"**。

### 4.3 「冷启动第一次」与「之后」的差别

| 维度 | 第一次（bit=0，`adreno_a6xx_gmu.c:1069`） | 之后（bit=1，`adreno_a6xx_gmu.c:1071`） |
|---|---|---|
| RSC 序列 uCode（`A6XX_RSCC_SEQ_MEM_0_DRV0`，a650 值 `0xEAAAE5A0/0xE1A1EBAB/0xA2E0A581/0xECAC82E2/0x0020EDAD`） | **写入** | 不写 |
| RSC PDC 握手寄存器（`PDC_SLAVE_ID_DRV0`、`HIDDEN_TCS_CMD*`、`PDC_SEQ_START_ADDR=0x4520`、`PDC_MATCH_VALUE_*`） | **写入** | 不写 |
| PDC（`a650: pdc_in_aop=true`） | 只写 `PDC_GPU_SEQ_START_ADDR=0` + `PDC_GPU_ENABLE_PDC=0x80000001`（`:187-188`、`:273-276`），**SEQ MEM / TCS1 / TCS3 全部跳过** | 不写 |
| RSC 唤醒握手（`RSCC_CONTROL_REQ=BIT(1)` → poll ACK → poll `RSCC_SEQ_BUSY_DRV0==0`） | **不走** | 走（`adreno_a6xx_gmu.c:448-467`） |
| TCM 内 FW 镜像加载（`load_gmu_fw`） | 走（`:1077`） | **也走**（同一 `GMU_COLD_BOOT` 分支，`:1075-1084`） |
| 前置条件 | 每次进 `GMU_COLD_BOOT` 分支都先写 `A6XX_GMU_GENERAL_7=1`（TCM retention，`:1065`） | 同左 |

**关键推论（容易踩坑）**：区分"冷/热"的**不是 `boot_state`**。`gmu_start()` 的三个状态分支（INIT/SUSPEND、SLUMBER、RESET）全部传 `GMU_COLD_BOOT`（`kgsl_gmu.c:1620-1621`、`:1644-1645`、`:1665-1666`），`gmu_start` 从不传 `GMU_WARM_BOOT`（枚举 `kgsl_gmu_core.h:31-35` 里定义了 `GMU_WARM_BOOT=0` 但本文件无使用点）。真正区分"首次/之后"的是 `GMU_BOOT_INIT_DONE` 位。

### 4.4 另一个易混的位：`GMU_RSCC_SLEEP_SEQ_DONE`

`GMU_RSCC_SLEEP_SEQ_DONE`（`kgsl_gmu_core.h:46`）与 `GMU_BOOT_INIT_DONE` 是**两个不同的位**，别搞混：

- 置位：`a6xx_rpmh_power_off_gpu()` 末尾（`adreno_a6xx_gmu.c:520`），即 GMU 已请求过 GPU 电源关闭。
- 清除：`a6xx_rpmh_power_on_gpu()` 唤醒成功后（`:472`）。
- 作用：`a6xx_rpmh_power_on_gpu()` 开头 `if (!test_bit(GMU_RSCC_SLEEP_SEQ_DONE, ...)) return 0;`（`:438-440`）——**没睡过就不需要唤醒**；`a6xx_rpmh_power_off_gpu()` 开头反之（`:489-490`）。

### 4.5 RSC / PDC 的寄存器来源（a650 特有分支）

| 对象 | a650 走哪条路 | 证据 |
|---|---|---|
| RSC 基址 | `adreno_dev->rscc_virt`（其他 a6xx 是 `gmu reg_virt + 0x23000`） | `adreno_a6xx_gmu.c:74-78` |
| RSC 映射 | DT 资源名 `"rscc"` → `devm_ioremap`，并记 `rscc_base = res->start - device->reg_phys` | `adreno.c:1315-1332`（调用点 `:1542`） |
| PDC cfg | 优先 `kgsl_gmu_pdc_cfg`，否则从 `kgsl_gmu_pdc_reg` + 偏移（a640v2 0x80000/0x280000，其余 0x90000/0x290000） | `adreno_a6xx_gmu.c:159-179` |
| PDC cfg | 优先 `kgsl_gmu_pdc_cfg`，否则从 `kgsl_gmu_pdc_reg` + 偏移（**a640v2：cfg 0x90000 / seq 0x290000**；**其余（含 a650）：cfg 0x80000 / seq 0x280000**） | `adreno_a6xx_gmu.c:159-179` |
| PDC 用到的 cmd-db 资源 | `xo.lvl`、`cx.lvl`、`mx.lvl`（任一为 0 则 `-ENOENT` 直接失败）；`vrm.soc` 仅 a620 用 | `adreno_a6xx_gmu.c:122-143`、`:233-240`、`:264-271` |

### 4.6 RPMh 使能与完成等待

- **使能 GMU 的 RPMh 客户端**：`a6xx_gmu_power_config()` 末尾，`ADRENO_FEATURE(adreno_dev, ADRENO_RPMH)` 为真时 `gmu_core_regrmw(A6XX_GMU_RPMH_CTRL, 0, RPMH_ENABLE_MASK)`（`adreno_a6xx_gmu.c:353-356`）。`RPMH_ENABLE_MASK` = `BIT(0)|BIT(4)|BIT(8)|BIT(9)|BIT(10)|BIT(11)`（`kgsl_gmu.h:41-52`）。a650 有 `ADRENO_RPMH`（`adreno-gpulist.h:1224`）。
- **CPU 侧等投票完成**：`a6xx_complete_rpmh_votes()` 轮询 `A6XX_RSCC_TCS0..3_DRV0_STATUS` 的 `BIT(0)`，每个 1 ms（`adreno_a6xx_gmu.c:739-753`，超时宏 `GPU_RESET_TIMEOUT=1 ms` `:294`）。调用点在 `a6xx_gmu_suspend()`（`:1239-1240`）。

## 5. §GDSC 寄存器语义

> 先回答任务里的分支：**本快照包含 gdsc 实现**，不需要写「快照未包含」。共三个文件：
> `drivers/clk/qcom/gdsc.c`（9846 B）、`drivers/clk/qcom/gdsc.h`（2428 B）、`drivers/clk/qcom/gdsc-regulator.c`（26243 B）。

### 5.1 位号到底在哪个文件

**注意：这些位号定义在 `.c` 里，不在 `gdsc.h` 里。** `gdsc.h` 只有 `struct gdsc` 与 `flags/PWRSTS` 位。

| 宏 | 位号 | 定义位置（文件:行） | 作用域 |
|---|---|---|---|
| `PWR_ON_MASK` | `BIT(31)` | `gdsc.c:26`；`gdsc-regulator.c:29` | GDSCR[31] = 电源状态/请求 |
| `EN_REST_WAIT_MASK` | `GENMASK(23,20)` | `gdsc.c:27` | 状态间等待（CXO 周期） |
| `EN_FEW_WAIT_MASK` | `GENMASK(19,16)` | `gdsc.c:28` | 同上 |
| `CLK_DIS_WAIT_MASK` | `GENMASK(15,12)` | `gdsc.c:29`；`gdsc-regulator.c:30` 作 `(0xF << 12)` | 同上 |
| `SW_OVERRIDE_MASK` | `BIT(2)` | `gdsc.c:30`；`gdsc-regulator.c:33` | 软件覆盖 |
| `HW_CONTROL_MASK` | `BIT(1)` | `gdsc.c:31`；`gdsc-regulator.c:34` | GDSCR[1] = 硬件控制模式 |
| `SW_COLLAPSE_MASK` | `BIT(0)` | `gdsc.c:32`；`gdsc-regulator.c:35` | GDSCR[0] = 软件塌缩（1=关） |
| `GMEM_CLAMP_IO_MASK` | `BIT(0)` | `gdsc.c:33`；`gdsc-regulator.c:38` | **domain-address 寄存器**的 clamp（不同的寄存器，同一位号） |
| `GMEM_RESET_MASK` | `BIT(4)` | `gdsc.c:34`；`gdsc-regulator.c:39` | 同上，复位 |
| `GDSC_POWER_UP_COMPLETE` | `BIT(16)` | `gdsc.c:37` | **CFG_GDSCR**（`gdsc.c:36` 注释、偏移 `CFG_GDSCR_OFFSET = 0x4` `:39`） |
| `GDSC_POWER_DOWN_COMPLETE` | `BIT(15)` | `gdsc.c:38` | 同上 |
| `RETAIN_MEM` | `BIT(14)` | `gdsc.c:46` | 保留 |
| `RETAIN_PERIPH` | `BIT(13)` | `gdsc.c:47` | 保留 |
| `RETAIN_FF_ENABLE_MASK` | `BIT(11)` | `gdsc-regulator.c:32` | 保留触发器（无 gdsc.c 对应项） |
| `TIMEOUT_US` | `500`（gdsc.c）/ `100`（gdsc-regulator.c） | `gdsc.c:49` / `gdsc-regulator.c:48` | **两个文件超时不同，别混用** |

### 5.2 `gdsc.h` 里到底有什么

`drivers/clk/qcom/gdsc.h`：

- `struct gdsc`（`:36-63`）：`gdscr`、`gds_hw_ctrl`、`clamp_io_ctrl`、`cxcs/cxc_count`、`pwrsts`、`flags`、`rcdev`、`resets`。
- `PWRSTS_*`（`:47-51`）：`PWRSTS_OFF BIT(0)`、`PWRSTS_RET BIT(1)`、`PWRSTS_ON BIT(2)`、组合值。
- `flags`（`:53-59`）：`VOTABLE BIT(0)`、`CLAMP_IO BIT(1)`、`HW_CTRL BIT(2)`、`SW_RESET BIT(3)`、`AON_RESET BIT(4)`、`POLL_CFG_GDSCR BIT(5)`、`ALWAYS_ON BIT(6)`。

> 注意命名区分：`HW_CTRL`（flag，BIT(2)）与 `HW_CONTROL_MASK`（寄存器位，BIT(1)）**不是同一个东西**。

### 5.3 `gdsc.c` 与 `gdsc-regulator.c` 两条路径的区别

| | `gdsc.c`（power-domain 路径） | `gdsc-regulator.c`（regulator 路径） |
|---|---|---|
| 注册 API | `gdsc_register(desc, rcdev, regmap)`（`gdsc.c` 导出，`gdsc.h:72-74`） | `platform_driver` + `of_match` `{ .compatible = "qcom,gdsc" }`（`gdsc-regulator.c:998`、`:1007`） |
| 状态判定 | `gdsc_check_status()`（`gdsc.c:59-93`）：有 `POLL_CFG_GDSCR` 时读 `gdscr + CFG_GDSCR_OFFSET` 看 `GDSC_POWER_UP_COMPLETE`（`:76-83`）；否则读 `PWR_ON_MASK`（`:85-90`） | 读 `PWR_ON_MASK`（`gdsc-regulator.c:116`、`:189`），votable 情况下还要看 `SW_COLLAPSE_MASK`（`:192-195`） |
| 开/关动作 | 写 `SW_COLLAPSE_MASK` / `HW_CONTROL_MASK`（`gdsc.c:97-99`、`:121-123`） | 先 `clamp_io_ctrl` 去 clamp（`:291-301`）、再清 `SW_COLLAPSE`；关时先置 `SW_COLLAPSE`、再 clamp（`:413`、`:436`） |
| 超时 | 500 µs（`gdsc.c:49`） | 100 µs（`gdsc-regulator.c:48`） |
| 谁用 | 静态声明 `struct gdsc` 的平台 clock 驱动（如 `mmcc-msm8996.c:3066`） | **kona 的 DT `qcom,gdsc` 节点走这条**；所以 `vddcx`/`vdd` 这两个 regulator 句柄最终落到这里 |

### 5.4 与 GMU 的直接关系

`gmu->cx_gdsc`/`gx_gdsc` 就是上述 `qcom,gdsc` regulator 的句柄（`kgsl_gmu.c:1060-1092` 拿句柄，`kgsl_gmu.h:198-199` 存指针）。因此：

- 开 CX GDSC = `regulator_enable(cx_gdsc)`（`kgsl_gmu.c:1472`），最终跑 `gdsc-regulator` 的 `.enable`。
- 判 CX 是否 on：`ADRENO_QUIRK_CX_GDSC` 时直接 `regulator_is_enabled(cx_gdsc)`，否则读 `A6XX_GPU_CC_CX_GDSCR` 的 `BIT(31)`（`adreno_a6xx_gmu.c:841-850`）—— 与 `PWR_ON_MASK BIT(31)` 语义一致。
- GX 侧的“先 enable 再 disable”实际上是**强制提高引用计数再加一减一**，让 clock 驱动真正执行一次关断（注释写在 `adreno_a6xx_gmu.c:1267-1271`）。

## 6. 总线（GBIF / ACP）开关

### 6.1 GBIF

| 时机 | 动作 | 证据 |
|---|---|---|
| GMU 启动前 | 清 `A6XX_GBIF_HALT=0x0`（仅 `adreno_has_gbif()`）。注释：reset 序列可能 assert 过 gbif halt，若 gdsc 没被 reset 就不会自清，故先清再启 GMU | `adreno_a6xx_gmu.c:375-381` |
| GPU 启动（_adreno_start） | `adreno_deassert_gbif_halt()`：`ADRENO_REG_GBIF_HALT = 0x0`；**GMU 使能时不清** `ADRENO_REG_RBBM_GBIF_HALT`（注释：a615 家族由 reset 自动清） | `adreno.c:2130`、`adreno.h:1840-1854` |
| GPU 关机（adreno_stop） | `adreno_clear_pending_transactions()`：GBIF 分支依次 halt GX（**仅非 GMU**）、client、arb，并每步等 ack；注释：GMU 使能时 GX halt 由 GMU FW 负责 | `adreno.c:1816-1868`（`:1822-1858`，注释 `:1824-1825`） |
| GMU 关机（a6xx_gmu_suspend） | `adreno_smmu_resume()`：若 GX 还开着先 halt `RBBM_GBIF_HALT`（GX），再 halt `GBIF_HALT`（CX/ARB） | `adreno_a6xx_gmu.c:1251-1252`；`adreno.c:1797-1810` |
| adreno_stop 本尾 | 若 GMU 使能则必须再 deassert，因为 GMU stop 需要访问系统内存 | `adreno.c:2456-2464`（注释原文） |

**halt mask 的数据来源**：`gpudev->gbif_client_halt_mask = A6XX_GBIF_CLIENT_HALT_MASK (BIT(0))`、`gbif_arb_halt_mask = A6XX_GBIF_ARB_HALT_MASK (BIT(1))`、`gbif_gx_halt_mask = A6XX_GBIF_GX_HALT_MASK (BIT(0))`（`adreno_a6xx.c:2383-2388`；宏定义 `a6xx_reg.h:891-893`）。注意 **GX 与 client 的 mask 宏值相同（都是 BIT(0)）**，但写的是不同寄存器。

**超时**：`VBIF_RESET_ACK_TIMEOUT = 100` ms（`adreno.h:249`），用于 `adreno_wait_for_halt_ack()`（`adreno.h:1822`）与 `do_gbif_halt()`（`adreno.c:1767`）。

### 6.2 ACP

**未体现。** 在 `drivers/gpu/msm/` 下对 `*.c` 与 `*.h` 做大小写不敏感 grep `acp`，**零命中**（也无 `ACP_*` 寄存器、时钟、电源域或开关）。

本快照的 GPU 总线侧只有：`GBIF`/`VBIF` halt、`gmu->pcl`/`gmu->ccl`（DDR/CNOC BW 投票）、`device->pwrctrl.gpu_cfg`（配置路径高/低 BW）。不推断 ACP 在其他子系统或另一版驱动中的存在。

---

## 7. 函数名映射（任务里点名的函数 vs 本快照真实符号）

本快照是 4.19 早期下游分支的命名，任务书里的几个函数名**在本快照不存在**（均经 `grep -rn \b<name>\b *.c *.h` 验证 0 命中）：

| 任务书名称 | 本快照对应物 | 证据 |
|---|---|---|
| `a6xx_gmu_probe()` | `gmu_probe()`（`static`，在 `kgsl_gmu.c`） | `kgsl_gmu.c:1291`；调用 `kgsl_gmu_core.c:46` ← `adreno.c:1503` |
| `a6xx_gmu_enable()` | `gmu_core_start()` → `gmu_start()` | `kgsl_gmu_core.c:123`；`kgsl_gmu.c:1594` |
| `a6xx_gmu_first_boot()` | 无独立函数；由 `a6xx_gmu_fw_start()` 内 `GMU_BOOT_INIT_DONE` 分支承担 | `adreno_a6xx_gmu.c:1062-1085` |
| `a6xx_power_on()` / `adreno_pm_resume()` / `a6xx_pm_resume()` | 无；由 `kgsl_pwrctrl_change_state()` → `kgsl_pwrctrl_enable()` + `adreno_start()`/`a6xx_start()` 承担 | `kgsl_pwrctrl.c:2600-2631`；`adreno.c:2075`/`:2285`；`adreno_a6xx.c:413` |
| `a6xx_gmu_rpmh_init()` | `gmu_rpmh_init()`（probe 期构表）+ `_load_gmu_rpmh_ucode()`（冷启动写 ucode） | `kgsl_gmu.c:878`；`adreno_a6xx_gmu.c:284` |
| `a6xx_gmu_sptprac_enable()` | **存在**（唯一命名完全对上的） | `adreno_a6xx_gmu.c:766` |
| `a6xx_gmu_power_config()` / `a6xx_gmu_gx_is_on()` | **存在** | `adreno_a6xx_gmu.c:311` / `:829` |

另外两个容易误用的点：

1. `gpudev->regulator_enable` 不是“GPU 稳压器开关”，a6xx 上是 `a6xx_sptprac_enable()`（`adreno_a6xx.c:917-920`，`adreno_a6xx.c:2718-2719` 注册），最终调 `a6xx_gmu_sptprac_enable()`；对 a650 是 no-op（见 §3.1）。
2. `gmu_core_isenabled()`（置 `GMU_ENABLED`，`kgsl_gmu.c:1407`）与 `gmu_core_gpmu_isenabled()`（置 `GMU_GPMU`，`kgsl_gmu_core.c:52-53`）是**两个不同的位**：前者表示“GMU 驱动就绪”，后者表示“本 GPU 用 GPMU 方案”。所有时钟/稳压器/总线早退判断用的是后者。

---

## 8. 未体现清单（诚实汇总）

| # | 项 | 状态 | 原因 |
|---|---|---|---|
| 1 | a650 的 clk 名字与顺序 | **未体现** | kona GPU/GMU DT（`kona.dtsi`/`kona-gpu.dtsi`）不在快照；只有驱动侧接受规则与 `MAX_GMU_CLKS=7`/`KGSL_MAX_CLKS=18` 上限 |
| 2 | a650 的 regulator 名字与顺序 | **未体现** | 同上；驱动只硬编码接受 `"vddcx"`/`"vdd"` |
| 3 | a650 的 GDSC 实例参数（基址/flags） | **未体现** | 同上；`qcom,gdsc` 节点在 DT |
| 4 | a650 是否置 `qcom,gpu-quirk-cx-gdsc` / `qcom,gpu-quirk-hfi-use-reg` | **未体现** | DT 属性（`adreno.c:782-800`） |
| 5 | `iface_clk`/`ahb_clk` “必须在 GMU 寄存器访问前开启”的断言 | **源码未明说** | 仅有 `gmu_enable_gdsc`→`gmu_enable_clks`→寄存器写的顺序证据 |
| 6 | `a6xx_gmu_rpmh_init` 这个符号 | **不存在** | 职责拆到 `gmu_rpmh_init` + `_load_gmu_rpmh_ucode` |
| 7 | ACP 相关总线开关 | **未体现** | `drivers/gpu/msm` 内 `acp` 零命中 |
| 8 | GMU 时钟具体哪一路是主时钟（`clks[0]`） | **未体现** | 由 DT `clock-names` 第 0 项决定 |
| 9 | `gmu_iommu_init` / `gmu_iommu_cb_probe` 的逐行细节 | 仅部分 | 本次只核到 `kgsl_gmu.c:337-367` 框架层；CB 注册细节未逐行展开 |

---

## 9. 复现命令（只读，均在 `drivers/gpu/msm/` 下执行）

```bash
# GMU 上电顺序（gdsc → clk → 首次寄存器写）
sed -n '1594,1640p' kgsl_gmu.c
# 首次/之后 分叉
sed -n '1048,1165p' adreno_a6xx_gmu.c
# RSC/PDC ucode
sed -n '70,288p' adreno_a6xx_gmu.c
# clk / regulator / gdsc 句柄获取
sed -n '992,1092p' kgsl_gmu.c
# GDSC 位号
grep -n 'MASK\|COMPLETE' ../../clk/qcom/gdsc.c ../../clk/qcom/gdsc-regulator.c
# 确认不存在符号
for s in a6xx_gmu_probe a6xx_gmu_first_boot a6xx_pm_resume a6xx_gmu_rpmh_init; do
  grep -rn "\b$s\b" *.c *.h || echo "$s: 0 hit"; done
# 确认 ACP 不存在
grep -rin acp *.c *.h || echo 'acp: 0 hit'
```

---

## 10. 一句话总结

GMU “能被访问/能启动”的最小前置链是：\
**`cx_gdsc`（`"vddcx"`）使能 → GMU 时钟列表按 DT 顺序 `clk_prepare_enable`（首项先定频 200 MHz）→ GMU 中断寄存器解掩码 → DDR BW 临时高票 → 首次冷启动写 RSC/PDC ucode + TCM FW → `CM3_SYSRESET=0` 并等 `FW_INIT_RESULT`**；之后每次启动只重写 TCM FW 并走 RSC 唤醒握手，不再重写 RSC/PDC ucode。`iface_clk`/`ahb_clk`/CX GDSC 的“必须”关系在源码里**没有文字断言**，只有调用顺序可以证明。


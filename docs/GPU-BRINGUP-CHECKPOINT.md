# GPU 适配阶段小结（2026-11-20 检查点）

> 本文是 GPU bring-up 到当前状态的**阶段性小结**，供后续接续。详细逐步记录见 `docs/research/gpu-*.md`、`plans/GPU-FACTS-DEVICE.md`、`plans/GPU-FAULT-ANALYSIS.md`。

## 一、已经打通的（有实测证据）

| 环节 | 证据 |
|---|---|
| GMU 电源/时钟（CX GDSC、`gmu_clk_src` 保持、GPUCC AHB）| `cx_gdscr=0xf8222000`、`cc_ahb=1`、`cc_gmu=0x80004220`，多次启动稳定 |
| GMU SMMU 上下文（4→7 段，特权 AP=00，noncached 区，IOVA 升序）| 叶子审计 `icache/log/hfi/dummy/ring/scratch/sqe` 全部 `ok` |
| GMU 固件装载（ITCM/DTCM/icache 字节比对）| ITCM[0..3] 与镜像一致、`fw_version=0x20010008` |
| CM3 冷启动 | `cold start success phase=8 blocks=16 fw_init_result=0x100` |
| RSCC/PDC/RPMH 初始化 | 与 `a6xx_gmu_rpmh_init` 对齐（A650 专属 RSC uCode、`pdc_in_aop`）|
| **HFI 命令通道** | 八条全 ack：`fw_ver(1)`、`performance(4)`、`bandwidth(3)`、`feature_ecp/clocks_on/bus_on/rail_on(11)`、`core_start(14)`、`start(10)`、`gx_bw_perf_vote(30)` |
| **GX 上电** | `sptprac_pwr_clk=0x00000000`（GDSC+时钟皆开）、`gx_gdscr=0xf8222800 pwr_on=1`、`gmu2host` bit27 |
| **GPU CSR 可读（曾成功）** | `tsb 0x00000000 ×4`、`rbbm_status=0x00000001` |
| **GPU 独立上下文** | `gpu context bank 2 ready ttbr0=0x00010000d3a53000`，叶子 `mapped` |
| **SQE 微码** | `a650_sqe.fw` 31632 B 嵌入、拷入 GPU 缓冲 `mismatches=0` |

## 二、关键结论（踩过的坑，都是源码级事实）

1. **HFI 缓冲必须放 `GMU_NONCACHED_KERNEL`（0x60000000+）**；放 0x10000000 段固件完全不认（`q0 read` 恒 0）。—— 这是 HFI 打通的真正原因。
2. **ranges 必须按 IOVA 升序**，否则 `ArmSmmu4KBuild` 判 overlap、context 不安装。
3. **CFU 写入顺序**：数据 → flush → 写指针 → flush → 门铃（否则固件读到 `write_index=0`）。
4. **这块 SMMU 是 EXIDS 模式**（`ID0.EXIDS=1`）：`SMR` bit31 为 RES0，流"有效"由 **`S2CR` bit10（EXIDVALID）** 决定，SID/MASK 为 16 位。写 legacy `0x80000000` 会被硬件丢弃。
5. **`A6XX_GBIF_HALT`（0x3c45）只能在 GX 关闭时清**（`adreno.c:2130`、`adreno_a6xx_gmu.c:377`）；在 GX 上电后清它会让 GPU 向未编程的 SMMU 发交易。
6. **GX 上电的正确方式是 8 档 DCVS 表 + `GX_BW_PERF_VOTE{freq=7}`**（`kgsl_gmu.c:526`、`hfi_send_dcvstbl`）；只有 2 档时固件算不出合法 `gfx.lvl`，GX 永不上电、OOB 也不应答。
7. **OOB 门铃**：`oob_gpu` = SET `BIT30` / ack `BIT31` / 用 `GMU2HOST_INTR_CLR` 清除；BIT22/BIT16 是 a630 分支的编码。
8. **GX keepalive**：`A6XX_GMU_GMU_PWR_COL_KEEPALIVE`（0x1F8C3 → 本窗口 0x1430C）=1 才能持续保电（`adreno_a6xx.c:1010`）。
9. **构建侧教训**：`out/<os>/<cfg>/tree/build/verified-root-host/keys/` 里的 owner 密钥"只生成一次、从不入库"；`rm -rf out` 会永久丢失它。payload 重建后必须重跑 `inject-menu-ui.py --scale 4`。

## 三、当前卡点

**GPU CSR 访问不稳定**：同一段序列（`GBIF_HALT=0` → 读 TSB/RBBM，或 OOB 尝试 → 读 RBBM），**有时全部通过、有时整机静默复位**，卡死点每次都不同：

| 轮次 | 卡死位置 |
|---|---|
| boot-exids | `GBIF_HALT=0` 之后、读 TSB 之前 |
| boot-cpb | 通过 TSB/RBBM，卡在 `S2CR` 写后（`REJECTED`，未启动 CP）|
| boot-readonly | 无探针输出（boot-args 丢了选择器）|
| boot-probe2 | 打印 `sptprac before` 后读 RBBM 时 |
| boot-keepalive | OOB attempt 2 入口（读 `HOST2GMU_INTR_EN_0`）|

已排除：时钟未开、AHB 被门控、`GBIF_HALT` 单因、keepalive 单因。

## 四、下一步（已定方案）

1. **全程埋点**：在 OOB 与 CSR 访问的**每一次寄存器读写前后**各打一行（`pre-EN0-read` / `post-SET-write` …），把"哪一条访问挂住"钉死（`kprintf` 同步写，不会被缓冲掩盖）；
2. 按 `a6xx_gpu_keepalive` + `A6XX_GPU_GMU_AO_GPU_CX_BUSY_MASK` 补齐 GX 保电；
3. CSR 稳定后回主线：`S2CR`（EXIDS 模式，SID 4 → GPU bank）→ `CP_RB_*`/`CP_SQE_INSTR_BASE`/`CP_APRIV_CNTL`/`CP_SQE_CNTL=1` → `CP_ME_INIT`（PM4 头 `0x70480008`）→ 轮询 `CP_RB_RPTR` → 第一条 PM4 NOP。

## 五、CP 启动配方（已核对，随时可用）

| 寄存器 | word 偏移 | 值 |
|---|---|---|
| `CP_RB_BASE` / `_HI` | 0x800 / 0x801 | ring VA `0x60030000` |
| `CP_RB_CNTL` | 0x802 | `0x20C` |
| `CP_RB_RPTR_ADDR` / `_HI` | 0x804 / 0x805 | scratch VA `0x60040000` |
| `CP_SQE_CNTL` | 0x808 | `1`（清 SQE_HALT）|
| `CP_SQE_INSTR_BASE_LO/HI` | 0x830 / 0x831 | sqe VA `0x60050000` |
| `CP_APRIV_CNTL` | 0x844 | `0x6E` |
| ring 内容 | — | `0x70480008` + `0x2f,3,0x20000000,0,0,0,0,0` |
| 门铃 | `CP_RB_WPTR` 0x807 = 9 | 轮询 `CP_RB_RPTR` 0x806 |

## 六、相关文件

- 探针：`package/DaguGpuSmmuProbe.cpp`（GMU/GPU 全流程）、`DaguGpuPowerProbe.cpp`、`DaguGpuSmmuProbe.cpp`
- 构建：`scripts/build-dagu-gmu-probe.py`（嵌入 `a650_gmu.bin` + `a650_sqe.fw`）
- 构建指南：`docs/BUILD-GUIDE-FULL.md`（含一次性 bootstrap，必须读）
- 记忆关键词：EXIDS / GBIF_HALT / DCVS 8 档 / noncached HFI / owner 密钥

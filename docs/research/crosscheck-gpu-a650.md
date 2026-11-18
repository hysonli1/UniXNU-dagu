# A650 GPU 调研 —— 差异报告（独立核对与补充）

> 核对对象：`UniXNU-dagu/docs/research/gpu-a650.md`（44006 B，下称「原文档」）与 `UniXNU-dagu/docs/PLAN-BASE-DRIVERS.md` §2（P0–P6）。
> 本文档**不重复**原文档内容，只列：①冲突/需修正 ②三处待确认的答复 ③联网新增证据。
> 方法：Mac 侧只读 `UniXNU/drivers/Adreno740`、`UniXNU/kits/AdrenoFirmware`、`UniXNU/scripts/derive-a740-*.py`、`UniXNU/docs/porting/gpu.md`、`components.toml`、`UniXNU-dagu/{board.toml,dts/dagu.dts,porting.toml}`；联网读 Linux `a6xx_catalog.c`/`a6xx_gpu.c`/`a6xx_gmu.c` 引用、Mesa freedreno 文档、unixnu.com 设备记录。
> 未构建、未改 `UniXNU/`。⚠️ = 二手/待实测；❌ = 仍未知。

---

## 0. 总体判断

原文档的**结论与路线是正确的**（不要从 A740 逆推寄存器；走 `Adreno650` fork + `A650Gmu` kit + 板级 glue；dagu 的 bank0 是不可绕过的结构性风险）。本次核对**没有推翻任何主结论**，但发现：

- **2 处需要修正**（原文档把「推断」写成了近似事实：A650 kernel BO 起始 VA；A740 `derive` 脚本的可参数化程度）；
- **1 处可以升级为已证实**（GMEM_BASE=0 / gmem=0x120000）；
- **4 项原文档未覆盖的 A650 专属 GMU 行为**（`FAL*_INTF`、RSCC、SPTPRAC clock、SQE 版本门限），它们直接影响 P2/P3 的判据；
- **1 项原文档未提的窗口归属差异**（dagu 的 `rscc` 在 GPU 节点上，不在 GMU 节点）→ 影响 `NativeAdrenoGmuPlatform` 的五窗口绑定。

---

## 1. 需要修正 / 需降级为「推断」的条目

### 1.1 【修正】A650 kernel BO 起始 VA —— 原文档写成了操作性结论，实际仍是推断

| | |
|---|---|
| 原文档说 | §3.3：「A650 的 GMEM 从 0 开始，所以 **kernel BO 必须整体上移到 0x120000 之上**，client VA 起点另行确定（A740 是 `0x1_00000000`）。⚠️」 |
| 我查到 | `gmem = SZ_1M + SZ_128K = 0x120000` 与 `GMEM_BASE = 0` 两条**可确认**（见 §2.1）。但「kernel BO 因此必须上移」是**推论**：Linux msm 的 BO 分配器（`msm_gem_vma` / `drm_mm`）与 GMEM 窗口是两套独立概念，`UCHE_GMEM_RANGE_MIN/MAX` 只是告诉 UCHE「GMEM 在哪」，并不强制 kernel BO 避开该区间。上游没有任何「A6xx kernel BO 从 gmem_size 起」的代码。 |
| 结论 | 原文档的 ⚠️ 标注是对的，但 §3.3 的行文读起来像结论。**建议改写为**：「GMEM 占 GPU VA 的 `[0, 0x120000)`；kernel BO 起始 VA **仍未取到**，候选为 `0x120000`（紧随 GMEM）或 `0x100000`（A740 的 SQE 起点风格），差 0x20000，**必须实测确认**。」 |
| 怎么定 | 见 §2.1 的三条验证路径。 |

### 1.2 【修正】A740 的 `derive` 脚本「硬编码 A7XX」比原文档估计的更彻底

原文档 §1.2 把 Adreno740 的 A7xx 专属点归结为「CP 启动 / ring 提交框架 / 中断掩码 / GMU 布局 / preemption」5 类。核对 `scripts/derive-a740-hwinit.py`、`derive-a740-pwrup.py` 后应补充：**A650 的寄存器表在生成阶段就会失败**，不是「改几个常量」：

- `derive-a740-hwinit.py:matches()` 里 `ORDER.index('A7XX')` 是**字面量**，无 CLI 参数；`derive-a740-pwrup.py` 里 `TARGET = 'A7XX'` 也是模块级常量。两者都没有 `--generation` 之类的入口。
- 更关键：`derive-a740-hwinit.py` 的 `GPU[]` 寄存器清单里混有 **A7XX-only 寄存器**：`CP_BV_APRIV_CNTL`、`CP_LPAC_APRIV_CNTL`、`RB_CMP_DBG_ECO_CNTL`、`CP_SQE_STAT_ADDR`、`CP_SQE_STAT_DATA`、`CP_BV_RB_RPTR_ADDR`、`RBBM_STATUS3`。把 `matches()` 改成 A6XX 后，`resolve()` 会对这些名字 `raise SystemExit('missing '+name)` —— 即**脚本会确定性失败并打印缺失符号**，这是好消息（早失败、可定位），但必须先把清单拆成「家族通用 / A7XX-only / A6XX-only」三组。
- `CP_APRIV_CNTL` **应当保留**：上游 a650 条目带 `ADRENO_QUIRK_HAS_HW_APRIV`（见 §2.1），说明 A650 有 HW APRIV。
- `derive-a740-hwinit.py` 还从 catalog 抓 `a740_hwcg[]` 与 `a730_protect_regs[]` + `DECLARE_ADRENO_PROTECT(a730_protect, N)`；A650 对应的是 **`a650_hwcg[]`** 与 **`a650_protect[]`**，宏为 **`DECLARE_ADRENO_PROTECT(a650_protect, N)`**。`a650_protect` 在上游的注释原文是 **"These are for a620 and a650"**。
- `derive-a740-pwrup.py` 抓 `a7xx_pwrup_reglist_regs[]`；A650 需要 A6xx 的等价 reglist（符号名**待确认**，需在 pinned `a6xx_catalog.c` 里 grep `pwrup_reglist`）。

> 影响：原文档「工作量量级」估计仍成立，但**建议把「写一个 `derive-a650-*.py`」显式列进 P3 的前置任务**，而不是散在「驱动的 A6xx 分支」里。

### 1.3 【补充，非冲突】A740 有 3 个 A650 需要的 catalog 字段，驱动里根本没有对应插槽

上游 a650 条目还带这三个值，`Adreno740` 的生成头**一个都没导出**：

| catalog 字段 | a650 值 | A740 侧是否存在 |
|---|---|---|
| `.gbif_cx` | `a640_gbif` | ❌ `NativeAdrenoA740HwInit.h` 无 `gbif_cx` 表 |
| `.gmu_cgc_mode` | `0x00020202` | ❌ 未导出（生成的 `A740_GPU_GMU_AO_GMU_CGC_*` 是另一组寄存器） |
| `.prim_fifo_threshold` | `0x00300200` | ❌ 未导出 |

→ 这三个必须新增为板级/世代常量，否则 `a6xx_hw_init` 的 hwcg 与 CP 前置设置不完整。**原文档 §2.1「最小文件集」应加一项。**

---

## 2. 三处「未取到/待确认」的答复

### 2.1 ① A650 kernel BO 起始 VA —— **仍未能取到**，但可把范围压死

已确认的两条（可升级原文档的 ⚠️ 为 ✅）：

- **GMEM = `0x120000`（SZ_1M + SZ_128K）**：上游 `a6xx_catalog.c` 的 a650 条目 `.chip_ids = ADRENO_CHIP_IDS(0x06050002)`, `.family = ADRENO_6XX_GEN3`, `.revn = 650`, `.gmem = SZ_1M + SZ_128K`。
  来源：<https://github.com/torvalds/linux/blob/2b414a95/drivers/gpu/drm/msm/adreno/a6xx_catalog.c>
- **`MSM_PARAM_GMEM_BASE` 对 A650 返回 0**：`adreno_get_param()` 的分支已从 `adreno_is_a650_family() || adreno_is_a740_family()` 改成 `info->family >= ADRENO_6XX_GEN4`，A650 属 `ADRENO_6XX_GEN3`，落在「返回 0」一侧。**且这是一次回归**（该改动曾让 A650 报错 GMEM_BASE 并造成严重渲染错误，后由「Fix GMEM_BASE for A650」修回）。
  来源：<https://mail.openwall.com/linux-kernel/2026/03/16/640>（含 patch 与 review 原文）

仍未取到 kernel BO 起始 VA。三条可行验证路径（按成本排序）：

1. **读 pinned 源码（最快）**：`adreno_gpu.c` / `a6xx_gpu.c` 里 `adreno_gpu->va_start` 的赋值，以及 `msm_gem_vma` 的 `drm_mm` 初值；同时看 `REG_A6XX_UCHE_GMEM_RANGE_MIN/MAX` 是否被 `a6xx_hw_init` 写成 `0 / gmem`。需要 `.cache/adreno-source`（**本机为空**，先跑 `UniXNU/scripts/fetch-adreno-inputs.py`）。
2. **读 `Adreno650` fork**（若拿到）：搜 `0x120000`、`gmem`、`va_start`、`NativeAdrenoGpuContext` 的 UCHE/VA 常量。
3. **实测**（最权威）：P0 探针里读 `CP_MEMPOOL` 之外的 VA 分配，或直接在 `NativeAdrenoAbiDeviceInfo` 里按候选值跑一次 clear，看 UCHE 是否踩到 GMEM。

> 判断：**候选 `0x120000` 的可能性高于 `0x100000`**，因为 `0x100000 < 0x120000` 会落进 GMEM。但这是推理，不是证据。

### 2.2 ② `a650_sqe.fw` 是否去掉首 dword —— **不去。首 dword 是版本头，保留在镜像里**

这是本次核对**最有价值的一条**，可以定论：

`a6xx_gpu.c` 的 `a6xx_ucode_check_version()` 对每个 SQE 名字做版本门限检查，a650 的分支原文是：

```c
} else if (!strcmp(sqe_name, "a650_sqe.fw")) {
    if ((buf[0] & 0xfff) >= 0x095) {
        /* ok */
    } else {
        /* "a650 SQE ucode is too old. Have version %x need at least %x" */
    }
}
```

要点三条：

1. **`buf[0]` 是微码文件的第 0 个 dword**，低 12 位是版本号 → **首 dword 未被剥离**（剥了就没有版本可查了）。
2. 同一函数的其他分支给出横向印证：`a630_sqe.fw` 要求 `>= 0x190`，`a660_sqe.fw` 另有门限；`buf[0]` 统一被当作 header/version 读取。
3. 装载侧 `a6xx_ucode_load()` 的做法是 `adreno_fw_create_bo(fw[ADRENO_FW_SQE], &sqe_iova)` 建 BO（**整文件，不偏移**），然后
   `gpu_write64(gpu, REG_A6XX_CP_SQE_INSTR_BASE, REG_A6XX_CP_SQE_INSTR_BASE+1, a6xx_gpu->sqe_iova);`
   —— `CP_SQE_INSTR_BASE` 指向文件起点。所以 CP 从 offset 0 开始取指，**首 dword 参与执行流**（它是合法指令位置，不是被跳过的头）。

**给 dagu 的操作含义**：`native_adreno_sqe_firmware_image` 直接整文件喂给 `NativeAdrenoCpInit` 的 `sqe_iova`，**不要**做 `+4` 偏移；同时应补一条 **版本校验**：`(le32(buf[0]) & 0xfff) >= 0x095`，否则 `NativeAdrenoCpInit::run()` 应在提交前就拒绝，而不是等到 `CP_ME_INIT` 超时。

> 交叉印证（较弱但方向一致）：Mesa freedreno 文档用 `qrisc-disasm -v a650_sqe.fw` 反汇编，示例里 `CP_SQE_STAT` 的 `PC: 00d7` 直接在 `00d7:` 行命中 —— 若文件被剥过一个 dword，PC 会整体错位 1。
> 来源：<https://docs.mesa3d.org/drivers/freedreno.html>

⚠️ 仍存疑的一点：`buf[0]` 的低 12 位是版本，但**已观察到 a650_sqe.fw 的实际版本号未知**（需 `xxd -l 4`）。这条实测成本极低，建议直接做。

### 2.3 ③ preemption record 大小与 `smmu_info` 布局 —— **A7xx 的布局不能套到 A650**

原文档把它和另外两条并列成「需要回填」，但核对后发现**这条对 A650 的答案与 A740 差一个分支**，属于「用错会错得很安静」的那类：

从 A7XX preemption 系列（`[PATCH v3 00/10] Preemption support for A7XX`）的宏定义：

```c
#define A6XX_PREEMPT_RECORD_MAGIC        0xAE399D6EUL
#define PREEMPT_RECORD_SIZE_FALLBACK(size) ((size) == 0 ? 4192 * SZ_1K : (size))
#define PREEMPT_OFFSET_SMMU_INFO          0
#define PREEMPT_OFFSET_PRIV_NON_SECURE    (PREEMPT_OFFSET_SMMU_INFO + 4096)
#define PREEMPT_OFFSET_PRIV_SECURE(size)  (PREEMPT_OFFSET_PRIV_NON_SECURE + PREEMPT_RECORD_SIZE_FALLBACK(size))
#define PREEMPT_SIZE(size)                (PREEMPT_OFFSET_PRIV_SECURE(size) + PREEMPT_RECORD_SIZE_FALLBACK(size))
```

即 A7xx 的 per-ring 对象是「`smmu_info`（1 页 4 KiB，含 `ttbr0` / `context_idr`，类型 `struct a7xx_cp_smmu_info`）+ `priv_non_secure` record + `priv_secure` record」，`CP_CONTEXT_SWITCH_SMMU_INFO` 写 `preempt_iova + PREEMPT_OFFSET_SMMU_INFO`。

**A650（ADRENO_6XX_GEN3）走的是 A6xx 路径，不是这条**：`a6xx_preempt_hw_init()` 里是

```c
/* Write a 0 to signal that we aren't switching pagetables */
gpu_write64(gpu, REG_A6XX_CP_CONTEXT_SWITCH_SMMU_INFO, 0);
```

且 A6xx 的 `preempt_init_ring()` 只分配一整块 `adreno_gpu->info->preempt_record_size`，填 `struct a6xx_preempt_record`（`magic/info/data/wptr/rptr/rptr_addr/rbase` 等），**没有 `smmu_info` 前缀、没有 4 KiB 对齐段、没有 secure/非 secure 双份**。

**结论与影响**：

- 大小：取自 `adreno_info.preempt_record_size`（a650 条目里的值**待确认**，需 grep pinned catalog）；`PREEMPT_RECORD_SIZE_FALLBACK` 的 4192 KiB 是 A7xx 的兜底，**不要**用于 A650。
- 布局：A650 是单一 `struct a6xx_preempt_record`；`smmu_info` 概念不存在于 A6xx 这一代。
- **但 P3 阶段可以完全绕开**：原文档已建议「第一阶段单 ring、不做 preemption」，这与 A6xx 的实际形态一致 —— 单 ring 时 `CP_CONTEXT_SWITCH_SMMU_INFO` 写 0 即可，不需要任何 record。**因此这一条不阻塞 P0–P4，只影响 P5 之后的多 ring/优先级。**
- 若要精确回填，权威读点是 pinned `a6xx_preempt.c`（`preempt_init_ring`、`a6xx_preempt_hw_init`）与 `a6xx_gpu.h` 的 `struct a6xx_preempt_record`；`Adreno740` 的 `NativeAdrenoPreempt.h`（8529 B）**不能**作为模板。

来源：<https://lore-kernel.gnuweeb.org/linux-arm-msm/20240905-preemption-a750-t-v3-0-fd947699f7bc@gmail.com/T/#t>、<https://lkml.rescloud.iu.edu/2408.3/04131.html>

---

## 3. 原文档未覆盖的 A650 专属 GMU 行为（直接影响 P2/P3 判据）

这四项在 `a6xx_gmu.c` 里都是 `adreno_is_a650_family()` 分支，**A740 的路径里一行都没有**，且 `A650Gmu` kit 是否已包含需逐条核对：

| # | 行为 | 上游位置 | 对 dagu 的影响 |
|---|---|---|---|
| 1 | **A650 不是 legacy GMU**：要 `gmu->rscc` 窗口 + icache 分配 `SZ_16M - SZ_16K` @ `0x04000`，与 a7xx 同组 | `a6xx_gmu_memory_alloc`/`a6xx_gmu_get_mmio` 的 `a650_family \|\| a7xx` 分支 | **好消息**：`NativeAdrenoGmuPlatform`/`ShengGmu` 的「RSCC 窗口」抽象本来就是为 a7xx 做的，A650 复用得上。原文档 §1.1 已记 icache@0x4000 ✅ |
| 2 | `a6xx_gmu_fw_start()` 里 **A650 专属**：`GPU_GMU_CX_GMU_CX_FALNEXT_INTF = 1`、`GPU_GMU_CX_GMU_CX_FAL_INTF = 1` | `a6xx_gmu_fw_start()` 开头的 `adreno_is_a650_family` 分支 | 缺这两写，GMU 可能起不来或起来但 FAL 不通 → P2 判据会挂在 `phase=6/8`。**原文档未提** |
| 3 | `gmu_rmw(gmu, REG_A6XX_GPU_GMU_GX_SPTPRAC_CLOCK_CONTROL, 0, 1)`，同属 `a650_family \|\| a7xx` | `a6xx_gmu_*` | 影响 GX 上电（P2 末尾 / P3 前） |
| 4 | `a6xx_sptprac_enable()` 只对 legacy GMU 有效（`WARN_ON(!gmu->legacy)`，且 `idle_level > GMU_IDLE_STATE_ACTIVE` 直接 return） | 同上 | **A650 不要照抄 A740 的 sptprac 序列**；alioth 实测 `sptp 0>0` 与「不做」一致 |

> 建议在原文档 P2 的「最小改动集」里显式列出第 2 项，并在判据里加一行：`FALNEXT_INTF/FAL_INTF 回读 == 1`。

---

## 4. 窗口归属：dagu 的 `rscc` 在 GPU 节点，不在 GMU 节点（原文档未提的差异）

- 原文档 §3.2 已记录 dagu stock FDT 事实：`rscc` 挂在 **GPU 节点**（`kgsl-3d0` 的 `0x3de0000+0x10000`），不在 GMU 节点。
- 但上游 `sm8250.dtsi` 与 alioth 的写法是把 `rscc` 放进 **gmu 的 `reg-names`**（`"gmu","rscc","gmu_pdc","gmu_pdc_seq"`）。<https://github.com/torvalds/linux/blob/5b9ec225d4ed222c411c7fbd9b6c781448aa8576/arch/arm64/boot/dts/qcom/sm8250.dtsi>
- `NativeAdrenoGmuPlatform.h` 要求 **五个窗口**（GMU core / RSCC / PDC / GPU 寄存器窗 / CX misc），由 `ShengGmuWindows` 枚举定序；`NativeAdrenoGmuService` 只按 `provider` 的 `reg` 顺序填窗（`NativeAdrenoGmuService.cpp` 的 `parseReg` → `gmu-window-bases` 属性）。
- → **dagu 会有一个窗口数/顺序不匹配的问题**：GMU 节点只有 2 个 `reg`（`0x3d6a000`、`0xb290000`、`0xb490000` 中 pdc_seq 归属待定），而 RSCC 在另一个节点上。
- 处置建议：板级 glue 不要依赖 `gmu-window-bases` 属性，改为**显式按 DT phandle 分别取** GPU/GMU/RSCC/PDC 窗口再 `bind()`；并把「CX misc」的来源标注为 ❌（dagu stock FDT 里未见独立 cx_misc 节点，可能需要从 `gpucc` 或 `kona.dtsi` 补）。

---

## 5. 联网新增证据（原文档 §8 标注「未能抓取 Linux 原文」的可升级项）

原文档 §8：「Linux：…（本次因网络限制**未能抓取原文**，文中的 Linux 侧数值均来自仓库内已有引用或搜索摘要 ⚠️）」。本次可升级以下条目：

### 5.1 `a6xx_catalog.c` 的 a650 条目（全文可比对字段）

```
.chip_ids = ADRENO_CHIP_IDS(0x06050002)     .family = ADRENO_6XX_GEN3
.revn = 650                                  .gmem = SZ_1M + SZ_128K
.fw = { [ADRENO_FW_SQE] = "a650_sqe.fw", [ADRENO_FW_GMU] = "a650_gmu.bin" }
.zapfw = "a650_zap.mdt"
.quirks = ADRENO_QUIRK_HAS_CACHED_COHERENT | ADRENO_QUIRK_HAS_HW_APRIV
.a6xx = { .hwcg = a650_hwcg, .protect = &a650_protect, .gbif_cx = a640_gbif,
          .gmu_cgc_mode = 0x00020202, .prim_fifo_threshold = 0x00300200 }
```
来源：<https://github.com/torvalds/linux/blob/2b414a95/drivers/gpu/drm/msm/adreno/a6xx_catalog.c>
（原文档的 `chip_id 0x06050002` ✅ 与 dagu stock FDT 一致，已交叉印证；`gmem` 由 ⚠️ 升 ✅。）

- `a650_protect[]` 的存在与归属：上游注释 **"These are for a620 and a650"**；`a630_protect` 覆盖 a615/a616/a618/a619/a630/a640/a680 —— **两者不可混用**。
  来源：<https://patchew.org/linux/20231205220526.417719-1-robdclark@gmail.com/20231205220526.417719-6-robdclark@gmail.com/>
- `ADRENO_QUIRK_HAS_CACHED_COHERENT` → 对应 `NativeAdrenoParamsOwnedCoherent` 的那条界线；`ADRENO_QUIRK_HAS_HW_APRIV` → `CP_APRIV_CNTL` 必须在 A6XX 寄存器清单里保留。

### 5.2 `a6xx_gmu.c` / `a6xx_gpu.c` 初始化序列要点（与原文档 §4 P2/P3 判据对齐）

`a6xx_gmu_fw_start()`（非 legacy 路径）顺序要点：

1. `(a650_family) → FALNEXT_INTF=1, FAL_INTF=1`（**A650 专属**）
2. `GMU_GENERAL_7 = 1`（寄存器保持 retention）
3. `a6xx_gmu_rpmh_init()` 一次（RPMh 微码），否则 `a6xx_rpmh_start()`
4. `a6xx_gmu_fw_load()`
5. `GMU_CM3_FW_INIT_RESULT = 0`、`GMU_CM3_BOOT_CONFIG = 0x02`、`GMU_HFI_QTBL_ADDR = hfi.iova`
6. `GMU_HFI_SFR_ADDR = chipid`（由 `rev.major/minor/patchid` 拼），`GPU_GMU_CX_GMU_PWR_COL_CP_MSG = log.iova | (size/4K - 1)`
7. `a6xx_gmu_power_config()` → `a6xx_gmu_start()`（起 CM3）→ 轮询 `CM3_FW_INIT_RESULT`
8. `a6xx_gmu_hfi_start()`：`GMU_HFI_CTRL_INIT = 1` → 轮询 `GMU_HFI_CTRL_STATUS & 1`（超时 100×10000 µs）

来源：<https://forgejo.catcrafts.net/Catcrafts/milos-linux/src/commit/2c0dbc3bd634f0ed8c0572e689e264d02e6f1609/drivers/gpu/drm/msm/adreno/a6xx_gmu.c>、<https://git.zx2c4.com/linux-dev/plain/drivers/gpu/drm/msm/adreno/a6xx_gmu.c>

**与 alioth 实测判据完全吻合**：`GMU firmware 16 blocks, version 20010008, cm3 1, HFI acked c6`（unixnu.com/zh/devices/alioth-taishang1024）。→ 原文档 P2 的判据行**可直接沿用**，无需改。

附：`a6xx_hw_init` 的 SQE 装载与 `CP_SQE_INSTR_BASE` 写法见 §2.2。

### 5.3 固件文件路径与体积（linux-firmware / 发行版）

| 固件 | 仓库内路径 | 体积 | 来源 |
|---|---|---|---|
| GMU | `qcom/a650_gmu.bin` | **待实测**（未取到体积） | linux-firmware；postmarketOS `firmware-qcom-adreno-a650` 确含 `/lib/firmware/qcom/a650_gmu.bin` 与 `/lib/firmware/qcom/a650_sqe.fw` <https://pkgs.postmarketos.org/contents?name=firmware-qcom-adreno-a650&repo=postmarketos&branch=v25.06&arch=aarch64> |
| SQE | `qcom/a650_sqe.fw`（发行版常 `.zst`） | **待实测** | 同上；Artix 的 `linux-firmware-qcom` 列 `usr/lib/firmware/qcom/a650_sqe.fw.zst` <https://packages.artixlinux.org/packages/system/any/linux-firmware-qcom/files/> |
| ZAP | `qcom/sm8250/a650_zap.mbn` | **待实测** | Artix 同页列 `usr/lib/firmware/qcom/sm8250/a650_zap.mbn.zst`（**注意带板级子目录 `sm8250/`**，与上游 `.zapfw = "a650_zap.mdt"` 的命名不同形态） |

> 与原文档 §3.1 的差异：原文档写「ZAP 必须本机（签名/机型绑定）」。**这条建议保留**，但需补充事实：linux-firmware 确实分发了 `sm8250/a650_zap.mbn`，而 kgsl/msm 的 ZAP 是由 **PIL + SCM 加载并由 TZ 校验**的，通用镜像在 dagu 上**可能**因安全启动/机型绑定失败 —— 「必须本机」是**保守且正确**的默认，但结论强度应从「必须」降为「优先，通用镜像作为 fallback 需实测」。体积一项原文档未给，本次也未能给出（GitHub raw 与 kernel.org 在本环境 404/超时），标注待实测。

### 5.4 Turnip 对 a650 的支持状态（原文档 §1.4 可加强）

- 官方文档：**"Turnip is a Vulkan 1.3 driver for Adreno 6xx GPUs"**，chips 支持列表以 `src/freedreno/common/freedreno_devices.py` 为准。
  来源：<https://docs.mesa3d.org/drivers/freedreno.html>
- Turnip 已**完成 Vulkan 1.3 conformance on Adreno 6xx**（含一次在 Android 上的官方 conformance run），a6xx 此前仅对 Vulkan 1.1 一致。
  来源：<https://www.collabora.com/news-and-blog/news-and-events/mesa-on-android-how-we-brought-turnip,-skiavk,-and-cuttlefish-to-ci.html>
- `freedreno_devices.py` 中 **a650 归入 `a6xx_gen3`**，关键参数：`num_sp_cores = 3`、`num_ccu = 3`、`fibers_per_sp = 128*2*16`、`reg_size_vec4 = 64`、`instr_cache_size = 127`（注释："Blob limits it to 128 but we hang with 128"）、`has_ccu_flush_bug = True`、`has_lrz_dir_tracking = True`、`SP_CHICKEN_BITS = 0x00001400`（"chicken bit that fixes cubic filtering"）。
  来源：<https://chromium.journaldev.googlesource.com/chromiumos/third_party/mesa/+/refs/heads/release-R114-15437.B-chromeos-freedreno/src/freedreno/common/freedreno_devices.py>
- 结论：**用户态不是风险点**。A650 在 Turnip 里是「已 conformant 的 gen3 一等公民」，`metal2vulkan → Turnip` 无需为 A650 加编译器分支。dagu 的缺口**100% 在内核后端**（与原文档 §0 一致，此处给出证据链）。

### 5.5 A650 的上游「同类机型」证据（可当第二参照）

除 alioth（A650 / SM8250）外，上游 A620（SM7250）是新近入库的 **A650 派生**，`.fw` 直接用 `a650_sqe.fw` + `a650_gmu.bin`、`.gmem = SZ_512K`、quirk 组合同 A650（`CACHED_COHERENT | HAS_HW_APRIV`），已在 OnePlus Nord 上用 Vulkan 实测。
来源：<https://lkml.iu.edu/hypermail/linux/kernel/2610.2/01265.html>
→ 用途：A620 证明「a650 的 SQE/GMU 固件 + protect 表」被多颗 GPU 共享，**固件来源不必唯一绑定 SM8250**，可作为 dagu 取不到本机固件时的降级输入。

---

## 6. 对 `PLAN-BASE-DRIVERS.md` §2（P0–P6）的具体修改建议

原文档的分阶段与判据总体保持。仅建议：

1. **P2**：最小改动集加「`FALNEXT_INTF`/`FAL_INTF = 1`」（§3 第 2 项）；判据加一行回读；并把「RSCC 来自 GPU 节点而非 GMU 节点」写进前置条件（§4）。
2. **P3**：前置任务显式加一条 **`derive-a650-hwinit.py` / `derive-a650-pwrup.py`**，并注明「寄存器清单需先拆通用/A7XX-only/A6XX-only，否则 `resolve()` 会 `SystemExit`」（§1.2）；补 `.gbif_cx` / `.gmu_cgc_mode` / `.prim_fifo_threshold` 三个常量（§1.3）。
3. **P3**：SQE 装载**不加 `+4` 偏移**，并加 `(buf[0] & 0xfff) >= 0x095` 的版本门限（§2.2）。
4. **P5**（多 ring/preemption）：明确「A650 用 A6xx 单 record 布局，不要照抄 A740 的 `smmu_info` 前缀」，且单 ring 阶段 `CP_CONTEXT_SWITCH_SMMU_INFO = 0` 即可（§2.3）。
5. **P0**：加一条读 `a650_sqe.fw` 的 `xxd -l 4`（拿真实版本号）与三个固件的 `sha256sum`/`ls -l` 体积 —— 这两个是原文档 §7.1 已要求、但本次仍未闭环的最小输入。

---

## 7. 仍未闭环的项（诚实边界）

| 项 | 状态 | 闭环方式 |
|---|---|---|
| A650 kernel BO 起始 VA | ❌ 仍未取到；范围压到「≥ 0x120000」 | `fetch-adreno-inputs.py` 后读 `adreno_gpu.c`/`a6xx_gpu.c`，或读 `Adreno650` fork，或 P0 实测 |
| `a650_sqe.fw` 真实版本号 / 三个固件体积 | ❌ | `xxd -l 4`、`ls -l`、`sha256sum` |
| a650 `preempt_record_size` 目录值 | ❌ | grep pinned `a6xx_catalog.c` |
| A6xx 的 `pwrup_reglist` 符号名与条目数 | ❌ | grep pinned `a6xx_catalog.c` 的 `pwrup_reglist` |
| 「CX misc」窗口在 SM8250/dagu 的来源 | ❌ | 读 `ShengGmuWindows` 的五个枚举 + dagu stock FDT 全节点比对 |
| `A650Gmu` kit 是否含 `FAL*_INTF` 两写 | ❌（本次未读 `A650Gmu.c` 全文） | 读 `refs/UniXNU-sm8250-common/kits/Sm8250Platform/A650Gmu.c` 冷启动段 |
| `a650_zap.mbn` 通用镜像能否在 dagu 通过 TZ 校验 | ❌ | 实测；fail 则必须本机 dump |
| 三个固件在 dagu 上的实际路径与签名形态 | ⚠️ 原文档 §3.1 已给命令，未执行 | 按原文档 §7.1 执行 adb 命令 |

---

## 8. 参考链接

- UniXNU GPU 移植总纲：<https://unixnu.com/porting/gpu>
- UniXNU Sm8550Platform（A740 的板级 kit）：<https://unixnu.com/drivers/sm8550-platform>
- UniXNU GopFramebuffer：<https://unixnu.com/drivers/gop-framebuffer>
- alioth（SM8250/A650，GPU `implemented`）适配记录：<https://unixnu.com/zh/devices/alioth-taishang1024>
- dagu（官方骨架，GPU `planned`）：<https://unixnu.com/zh/devices/dagu>
- Mesa freedreno / Turnip 总文档（含 `a650_sqe.fw` 反汇编示例）：<https://docs.mesa3d.org/drivers/freedreno.html>
- Turnip Vulkan 1.3 conformance on Adreno 6xx：<https://www.collabora.com/news-and-blog/news-and-events/mesa-on-android-how-we-brought-turnip,-skiavk,-and-cuttlefish-to-ci.html>
- `freedreno_devices.py`（a650 = a6xx_gen3）：<https://chromium.journaldev.googlesource.com/chromiumos/third_party/mesa/+/refs/heads/release-R114-15437.B-chromeos-freedreno/src/freedreno/common/freedreno_devices.py>
- Linux `a6xx_catalog.c`（a650 条目）：<https://github.com/torvalds/linux/blob/2b414a95/drivers/gpu/drm/msm/adreno/a6xx_catalog.c>
- Linux `a6xx_gmu.c`（非 legacy 启动序列）：<https://forgejo.catcrafts.net/Catcrafts/milos-linux/src/commit/2c0dbc3bd634f0ed8c0572e689e264d02e6f1609/drivers/gpu/drm/msm/adreno/a6xx_gmu.c>
- Linux `a6xx_gpu.c`（SQE 版本门限 / `CP_SQE_INSTR_BASE`）：<https://github.com/xanmod/linux/blob/d7499634db4f43d3347ae58c5931ad1c795d4cbf/drivers/gpu/drm/msm/adreno/a6xx_gpu.c>
- SM8250 GPU/GMU/SMMU DT 节点：<https://github.com/torvalds/linux/blob/5b9ec225d4ed222c411c7fbd9b6c781448aa8576/arch/arm64/boot/dts/qcom/sm8250.dtsi>
- `CP_PROTECT` 迁入 catalog（`a650_protect` 注释 "for a620 and a650"）：<https://patchew.org/linux/20231205220526.417719-1-robdclark@gmail.com/20231205220526.417719-6-robdclark@gmail.com/>
- A7XX preemption 布局宏（**A650 不适用**）：<https://lore-kernel.gnuweeb.org/linux-arm-msm/20240905-preemption-a750-t-v3-0-fd947699f7bc@gmail.com/T/#t>
- A650 GMEM_BASE 回归与修复：<https://mail.openwall.com/linux-kernel/2026/03/16/640>
- A620（A650 派生，共用 a650 固件）入库：<https://lkml.iu.edu/hypermail/linux/kernel/2610.2/01265.html>
- linux-firmware 中 a650 固件（postmarketOS 包内容）：<https://pkgs.postmarketos.org/contents?name=firmware-qcom-adreno-a650&repo=postmarketos&branch=v25.06&arch=aarch64>
- 发行版固件路径（`qcom/sm8250/a650_zap.mbn`）：<https://packages.artixlinux.org/packages/system/any/linux-firmware-qcom/files/>

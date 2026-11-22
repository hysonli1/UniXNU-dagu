/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Adreno650HwRegs.h - A650 寄存器偏移/常量表。
 *
 * 对应官方：NativeAdrenoPwrupRegs.h（A740 的 16 条 power-up 寄存器表）。
 * 本文件不是它的 1:1 翻译，而是把 A650 需要的偏移面（hw init 序、GMU 窗口、
 * CP_PROTECT 区间、GBIF/hwcg 表）集中成一张表，供 Adreno650 各 .cpp 引用。
 *
 * 数据来源（唯一来源，禁止推测）：plans/GPU/VENDOR-A650.md
 *   §3.1 A650 core 参数        VENDOR-A650.md:265-288
 *   §3.2 a6xx_start 寄存器序   VENDOR-A650.md:290-338
 *   §3.2.1 a650_hwcg_regs      VENDOR-A650.md:342-345
 *   §3.2.2 a650_gbif_regs      VENDOR-A650.md:347-355
 *   §3.2.3 a620_protected_regs VENDOR-A650.md:357-379
 *   §3.3 GMU 寄存器偏移        VENDOR-A650.md:381-483
 * 每条后面标了 VENDOR-A650.md 的行号；该文档查不到的写 TODO，不补、不猜。
 *
 * 单位（重要）：§3.3 明写 GMU 偏移是 dword 偏移（VENDOR-A650.md:385）。
 * §3.2 的偏移取自 a6xx_reg.h，文档未逐条声明单位，使用前按 TODO-UNIT 核对。
 *
 * 当前状态：纯数据，无代码、无硬件访问。下一步：见文件末尾 TODO 清单。
 */
#ifndef ADRENO650_HW_REGS_H
#define ADRENO650_HW_REGS_H

#include <stdint.h>

/* ------------------------------------------------------------------------- */
/* §3.1 A650 core 参数（VENDOR-A650.md:265-288）                              */
/* ------------------------------------------------------------------------- */

/* GMEM 实际容量 1152 KiB（SZ_1M + SZ_128K，源码注释 verified 1152kB）。 */
#define A650_GMEM_BYTES                  (1024u * 1024u + 128u * 1024u)  /* VENDOR-A650.md:274 */
#define A650_BUSY_MASK                   0xfffffffeu  /* VENDOR-A650.md:275 */
#define A650_BUS_WIDTH                   32u          /* VENDOR-A650.md:276 */
#define A650_PRIM_FIFO_THRESHOLD         0x00300000u  /* VENDOR-A650.md:277 */
#define A650_GMU_MAJOR                   2u           /* VENDOR-A650.md:278 */
#define A650_GMU_MINOR                   0u           /* VENDOR-A650.md:278 */
/* hang_detect: a650 = 0xcfffff，a650v2 = 0x3ffff（两个 core 定义不同）。 */
#define A650_HANG_DETECT_CYCLES          0x000cfffffu /* VENDOR-A650.md:286 */
#define A650V2_HANG_DETECT_CYCLES        0x00003ffffu /* VENDOR-A650.md:286 */
/* A650 家族 SP_NC_MODE_CNTL 的 uavflagprd_inv 固定为 2。 */
#define A650_SP_NC_UAVFLAGPRD_INV        2u           /* VENDOR-A650.md:321 */

/* 三个固件（名字逐字，区分大小写）。 */
#define A650_SQE_FW_NAME                 "a650_sqe.fw"   /* VENDOR-A650.md:279 */
#define A650_GMU_FW_NAME                 "a650_gmu.bin"  /* VENDOR-A650.md:280 */
#define A650_ZAP_NAME                    "a650_zap"      /* VENDOR-A650.md:281 */

/* ------------------------------------------------------------------------- */
/* §3.2 a6xx_start 逐条寄存器偏移（VENDOR-A650.md:296-338）                  */
/* 表序即写入顺序；偏移为 a6xx_reg.h 的 dword 偏移。                         */
/* ------------------------------------------------------------------------- */

#define A6XX_UCHE_GBIF_GX_CONFIG          0x00000E3Au  /* VENDOR-A650.md:298 (a6xx_reg.h:782) */
#define A6XX_RBBM_PERFCTR_GPU_BUSY_MASKED 0x0000050Bu  /* VENDOR-A650.md:299 (a6xx_reg.h:394) */
#define A6XX_UCHE_WRITE_RANGE_MAX_LO      0x00000E05u  /* VENDOR-A650.md:300 (a6xx_reg.h:756) */
#define A6XX_UCHE_WRITE_RANGE_MAX_HI      0x00000E06u  /* VENDOR-A650.md:301 (a6xx_reg.h:757) */
#define A6XX_UCHE_TRAP_BASE_LO            0x00000E09u  /* VENDOR-A650.md:302 (a6xx_reg.h:760) */
#define A6XX_UCHE_TRAP_BASE_HI            0x00000E0Au  /* VENDOR-A650.md:303 (a6xx_reg.h:761) */
#define A6XX_UCHE_WRITE_THRU_BASE_LO      0x00000E07u  /* VENDOR-A650.md:304 (a6xx_reg.h:758) */
#define A6XX_UCHE_WRITE_THRU_BASE_HI      0x00000E08u  /* VENDOR-A650.md:305 (a6xx_reg.h:759) */
#define A6XX_UCHE_GMEM_RANGE_MIN_LO       0x00000E0Bu  /* VENDOR-A650.md:306 (a6xx_reg.h:762) */
#define A6XX_UCHE_GMEM_RANGE_MIN_HI       0x00000E0Cu  /* VENDOR-A650.md:307 (a6xx_reg.h:763) */
#define A6XX_UCHE_GMEM_RANGE_MAX_LO       0x00000E0Du  /* VENDOR-A650.md:308 (a6xx_reg.h:764) */
#define A6XX_UCHE_GMEM_RANGE_MAX_HI       0x00000E0Eu  /* VENDOR-A650.md:309 (a6xx_reg.h:765) */
#define A6XX_UCHE_FILTER_CNTL             0x00000E18u  /* VENDOR-A650.md:310 (a6xx_reg.h:767) */
#define A6XX_UCHE_CACHE_WAYS              0x00000E17u  /* VENDOR-A650.md:311 (a6xx_reg.h:766) */
#define A6XX_CP_ROQ_THRESHOLDS_2          0x000008C2u  /* VENDOR-A650.md:312 (a6xx_reg.h:64) */
#define A6XX_CP_ROQ_THRESHOLDS_1          0x000008C1u  /* VENDOR-A650.md:313 (a6xx_reg.h:63) */
#define A6XX_CP_MEM_POOL_SIZE             0x000008C3u  /* VENDOR-A650.md:314 (a6xx_reg.h:65) */
#define A6XX_PC_DBG_ECO_CNTL              0x00009E00u  /* VENDOR-A650.md:315 (a6xx_reg.h:711) */
#define A6XX_CP_AHB_CNTL                  0x0000098Du  /* VENDOR-A650.md:316 (a6xx_reg.h:117) */
#define A6XX_RBBM_PERFCTR_CNTL            0x00000500u  /* VENDOR-A650.md:317 (a6xx_reg.h:383) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_SELECT_1 0x0001F842u /* VENDOR-A650.md:318 (a6xx_reg.h:1015) */
#define A6XX_RB_NC_MODE_CNTL              0x00008E08u  /* VENDOR-A650.md:319 (a6xx_reg.h:672) */
#define A6XX_TPL1_NC_MODE_CNTL            0x0000B604u  /* VENDOR-A650.md:320 (a6xx_reg.h:814) */
#define A6XX_SP_NC_MODE_CNTL              0x0000AE02u  /* VENDOR-A650.md:321 (a6xx_reg.h:786) */
#define A6XX_UCHE_MODE_CNTL               0x00000E01u  /* VENDOR-A650.md:322 (a6xx_reg.h:755) */
#define A6XX_RBBM_INTERFACE_HANG_INT_CNTL 0x0000001Fu  /* VENDOR-A650.md:323 (a6xx_reg.h:445) */
#define A6XX_UCHE_CLIENT_PF               0x00000E19u  /* VENDOR-A650.md:324 (a6xx_reg.h:768) */
#define A6XX_TPL1_BICUBIC_WEIGHTS_TABLE_0 0x0000B608u  /* VENDOR-A650.md:325 (a6xx_reg.h:815) */
#define A6XX_TPL1_BICUBIC_WEIGHTS_TABLE_1 0x0000B609u  /* VENDOR-A650.md:326 (a6xx_reg.h:816) */
#define A6XX_TPL1_BICUBIC_WEIGHTS_TABLE_2 0x0000B60Au  /* VENDOR-A650.md:327 (a6xx_reg.h:817) */
#define A6XX_TPL1_BICUBIC_WEIGHTS_TABLE_3 0x0000B60Bu  /* VENDOR-A650.md:328 (a6xx_reg.h:818) */
#define A6XX_TPL1_BICUBIC_WEIGHTS_TABLE_4 0x0000B60Cu  /* VENDOR-A650.md:329 (a6xx_reg.h:819) */
#define A6XX_RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE 0x00008E50u /* VENDOR-A650.md:333 (a6xx_reg.h:692) */
#define A6XX_GPU_GMU_AO_GPU_CX_BUSY_MASK  0x00023B0Eu  /* VENDOR-A650.md:334 (a6xx_reg.h:1095) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_SELECT_0 0x0001F841u /* VENDOR-A650.md:335 (a6xx_reg.h:1014) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_ENABLE 0x0001F840u  /* VENDOR-A650.md:336 (a6xx_reg.h:1013) */
#define A6XX_CP_PROTECT_CNTL              0x0000084Fu  /* VENDOR-A650.md:337 (a6xx_reg.h:69) */
#define A6XX_CP_PROTECT_REG(n)            (0x00000850u + (uint32_t)(n)) /* VENDOR-A650.md:338 (a6xx_reg.h:70) */
/* A6XX_CP_CHICKEN_DBG：VENDOR-A650.md:332 的偏移列写的是 "—"，没有值可抄。 */
/* TODO-REG: A6XX_CP_CHICKEN_DBG offset not in vendor doc (VENDOR-A650.md:332) */

/* A612 专用，A650 不写（VENDOR-A650.md:340 明确"只对 A612 生效"）。 */
#define A6XX_RBBM_BLOCK_GX_RETENTION_CNTL 0x000007FBu  /* VENDOR-A650.md:340 (A612 only) */
#define A6XX_RBBM_INT_2_MASK              0x00000010u  /* VENDOR-A650.md:340 (A612 only) */

/* ------------------------------------------------------------------------- */
/* §3.2.1 a650_hwcg_regs（49 条，VENDOR-A650.md:342-345）                    */
/* VENDOR 只抄了表首表尾两条，中间 47 条正文写明"全文见源码"，没有偏移/值。   */
/* ------------------------------------------------------------------------- */
/* TODO-HWCG: 49-entry a650_hwcg_regs table. 端点已抄，其余 47 条待从
 * adreno-gpulist.h:1169-1219 逐条取出后再填（当前不得编造）。
 *   首 {A6XX_RBBM_CLOCK_CNTL_SP0,   0x02222222}  VENDOR-A650.md:345
 *   尾 {A6XX_RBBM_CLOCK_HYST_GMU_GX, 0x00000555}  VENDOR-A650.md:345
 */

/* ------------------------------------------------------------------------- */
/* §3.2.2 a650_gbif_regs（5 条全表，VENDOR-A650.md:347-355）                 */
/* 名字与值齐全，但 §3.2.2 没给寄存器偏移（偏移在 a6xx_reg.h 里，需另取）。   */
/* ------------------------------------------------------------------------- */
struct A650GbifEntry {
    const char *name;      /* 宏名，见 VENDOR-A650.md:350-354 */
    uint32_t    dword_offset; /* TODO-GBIF: 偏移未在 VENDOR-A650.md 给出 */
    uint32_t    value;
};
static const struct A650GbifEntry kA650GbifRegs[] = {
    { "A6XX_GBIF_QSB_SIDE0",            0xFFFFFFFFu /* TODO-GBIF */, 0x00071620u }, /* VENDOR-A650.md:350 */
    { "A6XX_GBIF_QSB_SIDE1",            0xFFFFFFFFu /* TODO-GBIF */, 0x00071620u }, /* VENDOR-A650.md:351 */
    { "A6XX_GBIF_QSB_SIDE2",            0xFFFFFFFFu /* TODO-GBIF */, 0x00071620u }, /* VENDOR-A650.md:352 */
    { "A6XX_GBIF_QSB_SIDE3",            0xFFFFFFFFu /* TODO-GBIF */, 0x00071620u }, /* VENDOR-A650.md:353 */
    { "A6XX_RBBM_GBIF_CLIENT_QOS_CNTL", 0xFFFFFFFFu /* TODO-GBIF */, 0x00000003u }, /* VENDOR-A650.md:354 */
};

/* ------------------------------------------------------------------------- */
/* §3.2.3 a620_protected_regs（33 条，A650 复用；VENDOR-A650.md:357-379）    */
/* 格式 {A6XX_CP_PROTECT_REG + n, start, end, noaccess}，count = end - start。*/
/* ------------------------------------------------------------------------- */
struct A650ProtectRange {
    uint32_t slot;      /* n：CP_PROTECT_REG + n */
    uint32_t start;     /* 18 位字段，写入时 (start & 0x3ffff)   VENDOR-A650.md:338 */
    uint32_t end;       /* count = end - start                   VENDOR-A650.md:338 */
    uint32_t noaccess;  /* 写入时 << 31                          VENDOR-A650.md:338 */
};
static const struct A650ProtectRange kA650ProtectRanges[] = {
    {  0, 0x0000u, 0x04FFu, 0 }, /* VENDOR-A650.md:363 */
    {  1, 0x0501u, 0x0506u, 0 }, /* VENDOR-A650.md:364 */
    {  2, 0x050Bu, 0x07FFu, 0 }, /* VENDOR-A650.md:365 */
    {  3, 0x050Eu, 0x050Eu, 1 }, /* VENDOR-A650.md:366 */
    {  4, 0x0510u, 0x0510u, 1 }, /* VENDOR-A650.md:367 */
    {  5, 0x0534u, 0x0534u, 1 }, /* VENDOR-A650.md:368 */
    {  6, 0x0800u, 0x0882u, 1 }, /* VENDOR-A650.md:369 */
    {  7, 0x08A0u, 0x08A8u, 1 }, /* VENDOR-A650.md:370 */
    {  8, 0x08ABu, 0x08CFu, 1 }, /* VENDOR-A650.md:371 */
    {  9, 0x08D0u, 0x098Cu, 0 }, /* VENDOR-A650.md:372 */
    { 10, 0x0900u, 0x094Du, 1 }, /* VENDOR-A650.md:373 */
    { 11, 0x098Du, 0x0BFFu, 1 }, /* VENDOR-A650.md:374 */
    { 12, 0x0E00u, 0x0E01u, 1 }, /* VENDOR-A650.md:375 */
    { 13, 0x0E03u, 0x0E0Fu, 1 }, /* VENDOR-A650.md:376 */
    { 14, 0x3C00u, 0x3CC3u, 1 }, /* VENDOR-A650.md:377 */
    { 15, 0x3CC4u, 0x5CC3u, 0 }, /* VENDOR-A650.md:378 */
    { 16, 0x8630u, 0x87FFu, 1 }, /* VENDOR-A650.md:379 */
    { 17, 0x8E00u, 0x8E00u, 1 }, /* VENDOR-A650.md:363 */
    { 18, 0x8E08u, 0x8E08u, 1 }, /* VENDOR-A650.md:364 */
    { 19, 0x8E50u, 0x8E6Fu, 1 }, /* VENDOR-A650.md:365 */
    { 20, 0x8E80u, 0x90FFu, 1 }, /* VENDOR-A650.md:366 */
    { 21, 0x9624u, 0x97FFu, 1 }, /* VENDOR-A650.md:367 */
    { 22, 0x9E60u, 0x9E71u, 1 }, /* VENDOR-A650.md:368 */
    { 23, 0x9E78u, 0x9FFFu, 1 }, /* VENDOR-A650.md:369 */
    { 24, 0xA630u, 0xA7FFu, 1 }, /* VENDOR-A650.md:370 */
    { 25, 0xAE02u, 0xAE02u, 1 }, /* VENDOR-A650.md:371 */
    { 26, 0xAE50u, 0xB17Fu, 1 }, /* VENDOR-A650.md:372 */
    { 27, 0xB604u, 0xB604u, 1 }, /* VENDOR-A650.md:373 */
    { 28, 0xB608u, 0xB60Fu, 1 }, /* VENDOR-A650.md:374 */
    { 29, 0xBE02u, 0xBE03u, 1 }, /* VENDOR-A650.md:375 */
    { 30, 0xBE20u, 0xD5FFu, 1 }, /* VENDOR-A650.md:376 */
    { 31, 0xF000u, 0xFBFFu, 1 }, /* VENDOR-A650.md:377 */
    { 32, 0x0FC00u, 0x11BFFu, 0 }, /* VENDOR-A650.md:378 */
    { 47, 0x11C00u, 0x11C00u, 1 }, /* VENDOR-A650.md:379 */
};
#define A650_PROTECT_RANGE_COUNT (sizeof(kA650ProtectRanges) / sizeof(kA650ProtectRanges[0]))
/* 注：slot 32 的 end=0x11bff、slot 47 的 start/end=0x11c00 都超过 16 位，
 * 所以 start/end 用 uint32_t；打包公式见 VENDOR-A650.md:338。slot 33..46 在
 * VENDOR-A650.md:361-379 的表中不存在（只有 0..32 与 47），不要补空位。 */

/* ------------------------------------------------------------------------- */
/* §3.3 GMU 寄存器偏移（VENDOR-A650.md:381-483）                              */
/* 全表是 a6xx_reg.h:991-1113 的独立宏，没有数组。单位 = dword 偏移            */
/* （VENDOR-A650.md:385）；这些寄存器在 DT 资源名 kgsl_gmu_reg 的独立 MMIO     */
/* 窗口里，寻址前要减去 gmu2gpu_offset（由两个窗口的物理地址差决定，非常量，   */
/* VENDOR-A650.md:387）。本文件只抄偏移，不抄寻址逻辑。                        */
/* ------------------------------------------------------------------------- */

#define A6XX_GPU_GMU_GX_SPTPRAC_CLOCK_CONTROL  0x0001A880u /* VENDOR-A650.md:392 (a6xx_reg.h:991) */
#define A6XX_GMU_GX_SPTPRAC_POWER_CONTROL      0x0001A881u /* VENDOR-A650.md:393 (a6xx_reg.h:992) */
#define A6XX_GMU_CM3_ITCM_START                0x0001B400u /* VENDOR-A650.md:394 (a6xx_reg.h:993) */
#define A6XX_GMU_CM3_DTCM_START                0x0001C400u /* VENDOR-A650.md:395 (a6xx_reg.h:994) */
#define A6XX_GMU_NMI_CONTROL_STATUS            0x0001CBF0u /* VENDOR-A650.md:396 (a6xx_reg.h:995) */
#define A6XX_GMU_BOOT_SLUMBER_OPTION           0x0001CBF8u /* VENDOR-A650.md:397 (a6xx_reg.h:996) */
#define A6XX_GMU_GX_VOTE_IDX                   0x0001CBF9u /* VENDOR-A650.md:398 (a6xx_reg.h:997) */
#define A6XX_GMU_MX_VOTE_IDX                   0x0001CBFAu /* VENDOR-A650.md:399 (a6xx_reg.h:998) */
#define A6XX_GMU_DCVS_ACK_OPTION               0x0001CBFCu /* VENDOR-A650.md:400 (a6xx_reg.h:999) */
#define A6XX_GMU_DCVS_PERF_SETTING             0x0001CBFDu /* VENDOR-A650.md:401 (a6xx_reg.h:1000) */
#define A6XX_GMU_DCVS_BW_SETTING               0x0001CBFEu /* VENDOR-A650.md:402 (a6xx_reg.h:1001) */
#define A6XX_GMU_DCVS_RETURN                   0x0001CBFFu /* VENDOR-A650.md:403 (a6xx_reg.h:1002) */
#define A6XX_GMU_ICACHE_CONFIG                 0x0001F400u /* VENDOR-A650.md:404 (a6xx_reg.h:1003) */
#define A6XX_GMU_DCACHE_CONFIG                 0x0001F401u /* VENDOR-A650.md:405 (a6xx_reg.h:1004) */
#define A6XX_GMU_SYS_BUS_CONFIG                0x0001F40Fu /* VENDOR-A650.md:406 (a6xx_reg.h:1005) */
#define A6XX_GMU_CM3_SYSRESET                  0x0001F800u /* VENDOR-A650.md:407 (a6xx_reg.h:1006) */
#define A6XX_GMU_CM3_BOOT_CONFIG               0x0001F801u /* VENDOR-A650.md:408 (a6xx_reg.h:1007) */
#define A6XX_GMU_CX_GMU_WFI_CONFIG             0x0001F802u /* VENDOR-A650.md:409 (a6xx_reg.h:1008) */
#define A6XX_GMU_CX_GMU_WDOG_CTRL              0x0001F813u /* VENDOR-A650.md:410 (a6xx_reg.h:1009) */
#define A6XX_GMU_CM3_FW_BUSY                   0x0001F81Au /* VENDOR-A650.md:411 (a6xx_reg.h:1010) */
#define A6XX_GMU_CM3_FW_INIT_RESULT            0x0001F81Cu /* VENDOR-A650.md:412 (a6xx_reg.h:1011) */
#define A6XX_GMU_CM3_CFG                       0x0001F82Du /* VENDOR-A650.md:413 (a6xx_reg.h:1012) */
/* 0x1F840/0x1F841/0x1F842 三条已在 §3.2（VENDOR-A650.md:335,336,318）定义，同值，不重复 define。 */
/* XOCLK 计数器 0..5：每个 L/H 一对，连续 12 个。 */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_0_L 0x0001F844u /* VENDOR-A650.md:417 (a6xx_reg.h:1016) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_0_H 0x0001F845u /* VENDOR-A650.md:417 (a6xx_reg.h:1017) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_1_L 0x0001F846u /* VENDOR-A650.md:417 (a6xx_reg.h:1018) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_1_H 0x0001F847u /* VENDOR-A650.md:417 (a6xx_reg.h:1019) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_2_L 0x0001F848u /* VENDOR-A650.md:417 (a6xx_reg.h:1020) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_2_H 0x0001F849u /* VENDOR-A650.md:417 (a6xx_reg.h:1021) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_3_L 0x0001F84Au /* VENDOR-A650.md:417 (a6xx_reg.h:1022) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_3_H 0x0001F84Bu /* VENDOR-A650.md:417 (a6xx_reg.h:1023) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_4_L 0x0001F84Cu /* VENDOR-A650.md:417 (a6xx_reg.h:1024) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_4_H 0x0001F84Du /* VENDOR-A650.md:417 (a6xx_reg.h:1025) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_5_L 0x0001F84Eu /* VENDOR-A650.md:417 (a6xx_reg.h:1026) */
#define A6XX_GMU_CX_GMU_POWER_COUNTER_XOCLK_5_H 0x0001F84Fu /* VENDOR-A650.md:417 (a6xx_reg.h:1027) */

#define A6XX_GMU_CX_GMU_ALWAYS_ON_COUNTER_L    0x0001F888u /* VENDOR-A650.md:418 (a6xx_reg.h:1028) */
#define A6XX_GMU_CX_GMU_ALWAYS_ON_COUNTER_H    0x0001F889u /* VENDOR-A650.md:419 (a6xx_reg.h:1029) */
#define A6XX_GMU_PWR_COL_INTER_FRAME_CTRL      0x0001F8C0u /* VENDOR-A650.md:420 (a6xx_reg.h:1030) */
#define A6XX_GMU_PWR_COL_INTER_FRAME_HYST      0x0001F8C1u /* VENDOR-A650.md:421 (a6xx_reg.h:1031) */
#define A6XX_GMU_PWR_COL_SPTPRAC_HYST          0x0001F8C2u /* VENDOR-A650.md:422 (a6xx_reg.h:1032) */
#define A6XX_GMU_SPTPRAC_PWR_CLK_STATUS        0x0001F8D0u /* VENDOR-A650.md:423 (a6xx_reg.h:1033) */
#define A6XX_GMU_GPU_NAP_CTRL                  0x0001F8E4u /* VENDOR-A650.md:424 (a6xx_reg.h:1034) */
#define A6XX_GMU_RPMH_CTRL                     0x0001F8E8u /* VENDOR-A650.md:425 (a6xx_reg.h:1035) */
#define A6XX_GMU_RPMH_HYST_CTRL                0x0001F8E9u /* VENDOR-A650.md:426 (a6xx_reg.h:1036) */
#define A6XX_GPU_GMU_CX_GMU_RPMH_POWER_STATE   0x0001F8ECu /* VENDOR-A650.md:427 (a6xx_reg.h:1037) */
#define A6XX_GPU_GMU_CX_GMU_PWR_COL_CP_MSG     0x0001F900u /* VENDOR-A650.md:428 (a6xx_reg.h:1038) */
#define A6XX_GPU_GMU_CX_GMU_PWR_COL_CP_RESP    0x0001F901u /* VENDOR-A650.md:429 (a6xx_reg.h:1039) */
#define A6XX_GMU_BOOT_KMD_LM_HANDSHAKE         0x0001F9F0u /* VENDOR-A650.md:430 (a6xx_reg.h:1040) */
#define A6XX_GMU_LLM_GLM_SLEEP_CTRL            0x0001F957u /* VENDOR-A650.md:431 (a6xx_reg.h:1041) */
#define A6XX_GMU_LLM_GLM_SLEEP_STATUS          0x0001F958u /* VENDOR-A650.md:432 (a6xx_reg.h:1042) */
/* 1045/1046 与上面的 1028/1029 同值，是两个不同宏名的别名（VENDOR-A650.md:433-434）。 */
#define A6XX_GMU_ALWAYS_ON_COUNTER_L           0x0001F888u /* VENDOR-A650.md:433 (a6xx_reg.h:1045) */
#define A6XX_GMU_ALWAYS_ON_COUNTER_H           0x0001F889u /* VENDOR-A650.md:434 (a6xx_reg.h:1046) */
#define A6XX_GMU_GMU_PWR_COL_KEEPALIVE         0x0001F8C3u /* VENDOR-A650.md:435 (a6xx_reg.h:1047) */
#define A6XX_GMU_HFI_CTRL_STATUS               0x0001F980u /* VENDOR-A650.md:436 (a6xx_reg.h:1048) */
#define A6XX_GMU_HFI_VERSION_INFO              0x0001F981u /* VENDOR-A650.md:437 (a6xx_reg.h:1049) */
#define A6XX_GMU_HFI_SFR_ADDR                  0x0001F982u /* VENDOR-A650.md:438 (a6xx_reg.h:1050) */
#define A6XX_GMU_HFI_MMAP_ADDR                 0x0001F983u /* VENDOR-A650.md:439 (a6xx_reg.h:1051) */
#define A6XX_GMU_HFI_QTBL_INFO                 0x0001F984u /* VENDOR-A650.md:440 (a6xx_reg.h:1052) */
#define A6XX_GMU_HFI_QTBL_ADDR                 0x0001F985u /* VENDOR-A650.md:441 (a6xx_reg.h:1053) */
#define A6XX_GMU_HFI_CTRL_INIT                 0x0001F986u /* VENDOR-A650.md:442 (a6xx_reg.h:1054) */
#define A6XX_GMU_GMU2HOST_INTR_SET             0x0001F990u /* VENDOR-A650.md:443 (a6xx_reg.h:1055) */
#define A6XX_GMU_GMU2HOST_INTR_CLR             0x0001F991u /* VENDOR-A650.md:444 (a6xx_reg.h:1056) */
#define A6XX_GMU_GMU2HOST_INTR_INFO            0x0001F992u /* VENDOR-A650.md:445 (a6xx_reg.h:1057) */
#define A6XX_GMU_GMU2HOST_INTR_MASK            0x0001F993u /* VENDOR-A650.md:446 (a6xx_reg.h:1058) */
#define A6XX_GMU_HOST2GMU_INTR_SET             0x0001F994u /* VENDOR-A650.md:447 (a6xx_reg.h:1059) */
#define A6XX_GMU_HOST2GMU_INTR_CLR             0x0001F995u /* VENDOR-A650.md:448 (a6xx_reg.h:1060) */
#define A6XX_GMU_HOST2GMU_INTR_RAW_INFO        0x0001F996u /* VENDOR-A650.md:449 (a6xx_reg.h:1061) */
#define A6XX_GMU_HOST2GMU_INTR_EN_0            0x0001F997u /* VENDOR-A650.md:450 (a6xx_reg.h:1062) */
#define A6XX_GMU_HOST2GMU_INTR_EN_1            0x0001F998u /* VENDOR-A650.md:450 (a6xx_reg.h:1063) */
#define A6XX_GMU_HOST2GMU_INTR_EN_2            0x0001F999u /* VENDOR-A650.md:450 (a6xx_reg.h:1064) */
#define A6XX_GMU_HOST2GMU_INTR_EN_3            0x0001F99Au /* VENDOR-A650.md:450 (a6xx_reg.h:1065) */
#define A6XX_GMU_HOST2GMU_INTR_INFO_0          0x0001F99Bu /* VENDOR-A650.md:451 (a6xx_reg.h:1066) */
#define A6XX_GMU_HOST2GMU_INTR_INFO_1          0x0001F99Cu /* VENDOR-A650.md:451 (a6xx_reg.h:1067) */
#define A6XX_GMU_HOST2GMU_INTR_INFO_2          0x0001F99Du /* VENDOR-A650.md:451 (a6xx_reg.h:1068) */
#define A6XX_GMU_HOST2GMU_INTR_INFO_3          0x0001F99Eu /* VENDOR-A650.md:451 (a6xx_reg.h:1069) */
#define A6XX_GMU_GENERAL_0                     0x0001F9C5u /* VENDOR-A650.md:452 (a6xx_reg.h:1070) */
#define A6XX_GMU_GENERAL_1                     0x0001F9C6u /* VENDOR-A650.md:453 (a6xx_reg.h:1071) */
#define A6XX_GMU_GENERAL_6                     0x0001F9CBu /* VENDOR-A650.md:454 (a6xx_reg.h:1072) */
#define A6XX_GMU_GENERAL_7                     0x0001F9CCu /* VENDOR-A650.md:455 (a6xx_reg.h:1073) */
#define A6XX_GMU_ISENSE_CTRL                   0x0001F95Du /* VENDOR-A650.md:456 (a6xx_reg.h:1076) */
#define A6XX_GPU_GMU_CX_GMU_ISENSE_CTRL        0x0001F95Du /* VENDOR-A650.md:457 (a6xx_reg.h:1077) */
#define A6XX_GPU_GMU_CX_GMU_PWR_THRESHOLD      0x0001F94Du /* VENDOR-A650.md:458 (a6xx_reg.h:1081) */
#define A6XX_GPU_GMU_CX_GMU_CX_FAL_INTF        0x0001F8F0u /* VENDOR-A650.md:459 (a6xx_reg.h:1084) */
#define A6XX_GMU_AO_INTERRUPT_EN               0x00023B03u /* VENDOR-A650.md:460 (a6xx_reg.h:1086) */
#define A6XX_GMU_AO_HOST_INTERRUPT_CLR         0x00023B04u /* VENDOR-A650.md:461 (a6xx_reg.h:1087) */
#define A6XX_GMU_AO_HOST_INTERRUPT_STATUS      0x00023B05u /* VENDOR-A650.md:462 (a6xx_reg.h:1088) */
#define A6XX_GMU_AO_HOST_INTERRUPT_MASK        0x00023B06u /* VENDOR-A650.md:463 (a6xx_reg.h:1089) */
#define A6XX_GPU_GMU_AO_GMU_CGC_MODE_CNTL      0x00023B09u /* VENDOR-A650.md:464 (a6xx_reg.h:1090) */
#define A6XX_GPU_GMU_AO_GMU_CGC_DELAY_CNTL     0x00023B0Au /* VENDOR-A650.md:465 (a6xx_reg.h:1091) */
#define A6XX_GPU_GMU_AO_GMU_CGC_HYST_CNTL      0x00023B0Bu /* VENDOR-A650.md:466 (a6xx_reg.h:1092) */
#define A6XX_GPU_GMU_AO_GPU_CX_BUSY_STATUS     0x00023B0Cu /* VENDOR-A650.md:467 (a6xx_reg.h:1093) */
#define A6XX_GPU_GMU_AO_GPU_CX_BUSY_STATUS2    0x00023B0Du /* VENDOR-A650.md:468 (a6xx_reg.h:1094) */
/* 0x23B0E 已在 §3.2（VENDOR-A650.md:334）定义，同值，不重复 define。 */
#define A6XX_GMU_AO_AHB_FENCE_CTRL             0x00023B10u /* VENDOR-A650.md:470 (a6xx_reg.h:1096) */
#define A6XX_GMU_AHB_FENCE_STATUS              0x00023B13u /* VENDOR-A650.md:471 (a6xx_reg.h:1097) */
#define A6XX_GMU_AHB_FENCE_STATUS_CLR          0x00023B14u /* VENDOR-A650.md:472 (a6xx_reg.h:1098) */
#define A6XX_GMU_RBBM_INT_UNMASKED_STATUS      0x00023B15u /* VENDOR-A650.md:473 (a6xx_reg.h:1099) */
#define A6XX_GMU_AO_SPARE_CNTL                 0x00023B16u /* VENDOR-A650.md:474 (a6xx_reg.h:1100) */
#define A6XX_GMU_AO_RGMU_GLM_SLEEP_CTRL        0x00023B80u /* VENDOR-A650.md:475 (a6xx_reg.h:1103) */
#define A6XX_GMU_AO_RGMU_GLM_SLEEP_STATUS      0x00023B81u /* VENDOR-A650.md:476 (a6xx_reg.h:1104) */
#define A6XX_GMU_AO_RGMU_GLM_HW_CRC_DISABLE    0x00023B82u /* VENDOR-A650.md:477 (a6xx_reg.h:1105) */
#define A6XX_GMU_RSCC_CONTROL_REQ              0x00023B07u /* VENDOR-A650.md:478 (a6xx_reg.h:1108) */
#define A6XX_GMU_RSCC_CONTROL_ACK              0x00023B08u /* VENDOR-A650.md:479 (a6xx_reg.h:1109) */
#define A6XX_GMU_AHB_FENCE_RANGE_0             0x00023B11u /* VENDOR-A650.md:480 (a6xx_reg.h:1112) */
#define A6XX_GMU_AHB_FENCE_RANGE_1             0x00023B12u /* VENDOR-A650.md:481 (a6xx_reg.h:1113) */
/* 1118 在 §3.3 表里但不在 kgsl_gmu_reg 窗口内，是 CX GDSC 状态（VENDOR-A650.md:482）。 */
#define A6XX_GPU_CC_CX_GDSCR                   0x0002441Bu /* VENDOR-A650.md:482 (a6xx_reg.h:1118) */

/* TODO-UNIT: §3.2 的偏移取自 a6xx_reg.h，VENDOR 未逐条声明单位；§3.3 明写是
 * dword（VENDOR-A650.md:385）。实现前先用 adreno_a6xx.c 的读法确认 §3.2 也是
 * dword，再决定 MMIO 换算（×4）——本文件不替读者猜。 */

#endif /* ADRENO650_HW_REGS_H */

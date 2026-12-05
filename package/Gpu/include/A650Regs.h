/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 650 寄存器偏移（dword 偏移，a6xx.xml / vendor a6xx_reg.h）。
 *
 * 收敛原因：CP 与 IRQ 两侧原先各自定义 `RBBM_INT_0_MASK`、`CP_INT_STATUS`
 * 一类偏移，还出现过掩码写成 `0x03D0E242`（错误值）却没人发现的情况。
 * 现在所有 GPU 侧寄存器偏移只在本文件定义，且每个值都标注来源。
 *
 * 注意：`RBBM_INT_0_MASK` 与 `CP_INT_STATUS` 是**位标志**寄存器，不是 ARMv8
 * DFSR 式的 FS 状态码；宽限期内的位定义见 `irq/A650Irq.cpp`。
 */
#ifndef DAGU_GPU_A650_REGS_H
#define DAGU_GPU_A650_REGS_H
#include "GpuTypes.h"

namespace dagu_gpu {
namespace regs {

/* ---- CP（a6xx_reg.h） ---- */
constexpr UINT32 kCpRbBase         = 0x800;
constexpr UINT32 kCpRbBaseHi       = 0x801;
constexpr UINT32 kCpRbCntl         = 0x802;
constexpr UINT32 kCpRbRptrAddr     = 0x804;
constexpr UINT32 kCpRbRptrAddrHi   = 0x805;
constexpr UINT32 kCpRbRptr         = 0x806;   /* read only */
constexpr UINT32 kCpRbWptr         = 0x807;
constexpr UINT32 kCpSqeCntl        = 0x808;
constexpr UINT32 kCpSqeInstrBase   = 0x830;
constexpr UINT32 kCpSqeInstrBaseHi = 0x831;
constexpr UINT32 kCpHwFault        = 0x821;
constexpr UINT32 kCpIntStatus      = 0x823;
constexpr UINT32 kCpAprivCntl      = 0x844;
constexpr UINT32 kCpRoqThresholds1 = 0x8c1;
constexpr UINT32 kCpRoqThresholds2 = 0x8c2;
constexpr UINT32 kCpMemPoolSize    = 0x8c3;
constexpr UINT32 kCpAhbCntl        = 0x98d;
/* CP_PROTECT_CNTL + 表（Linux a6xx_hw_init → a650_protect[39]）。表是**连续 38 项**
 * 写在 BASE+0..37，第 39 项单独写在 BASE+47（J716fA650Cp.c:435-440）。 */
constexpr UINT32 kCpProtectCntl     = 0x84f;
constexpr UINT32 kCpProtectBase     = 0x850;
constexpr UINT32 kCpProtectStatus   = 0x824;   /* 超时诊断：哪一项命中了保护 */
/* CP_SCRATCH(2)：A6XX 的 CP_SCRATCH 从 0x884 起（0x884 是 0 号），2 号 = 0x885。
 * 参考实现同一偏移（J716fA650Cp.c:42 A650_REG_CP_SCRATCH_2、
 * J716fA650Ring.cpp:20 RingScratch）。fence 包前写 seq，超时时可读出“CP 看到哪个提交”。 */
constexpr UINT32 kCpScratch2        = 0x885;
/* CP_IBn_BASE / CP_IBn_REM：CP 当前正在取哪一段 IB、还剩多少 dwords。 */
constexpr UINT32 kCpIb1Base         = 0x928;
constexpr UINT32 kCpIb1BaseHi       = 0x929;
constexpr UINT32 kCpIb1Rem          = 0x92a;
constexpr UINT32 kCpIb2Base         = 0x92b;
constexpr UINT32 kCpIb2Rem          = 0x92d;
constexpr UINT32 kCpPerfctrCpSel0   = 0x8d0;   /* A6XX_CP_PERFCTR_CP_SEL_0 */
/* ---- RBBM / 全局 ---- */
constexpr UINT32 kRbbmGbifHalt     = 0x016;
constexpr UINT32 kRbbmInterfaceHangIntCntl = 0x01f;  /* A6XX_RBBM_INTERFACE_HANG_INT_CNTL（a6xx_reg.h:445） */
/* **唯一的清位口**：把要清的状态位原样写进来（adreno.c:701-711、GpuProbe.cpp:1011）。 */
constexpr UINT32 kRbbmIntClearCmd  = 0x037;   /* A6XX_RBBM_INT_CLEAR_CMD（a6xx_reg.h:446） */
constexpr UINT32 kRbbmInt0Mask     = 0x038;   /* A6XX_RBBM_INT_0_MASK */
constexpr UINT32 kRbbmStatus       = 0x210;
/* **只读**：写它既不置位也不清位（kgsl 全树无写点，参考实现只读）。 */
constexpr UINT32 kRbbmInt0Status   = 0x201;   /* A6XX_RBBM_INT_0_STATUS（a6xx_reg.h:123） */
constexpr UINT32 kGpuGbifHalt      = 0x3c45;
constexpr UINT32 kGpuGbifHaltAck   = 0x3c46;   /* 写 GbifHalt 后等这里的 client/arb ack */

/* ---- RBBM SECVID（TrustZone 内存窗口，a6xx_gpu.c:330-339 显式关掉） ----
 * TRUSTED_BASE 是 64 位，0xF800 是 LO、0xF801 是 HI（相邻 dword）。 */
constexpr UINT32 kRbbmSecvidTrustCntl       = 0xf400;   /* 1=secure, 0=non-secure (GpuProbe.cpp:759) */
constexpr UINT32 kRbbmSecvidTsbTrustedBase  = 0xf800;   /* 64 位 */
constexpr UINT32 kRbbmSecvidTsbTrustedSize  = 0xf802;
constexpr UINT32 kRbbmSecvidTsbCntl         = 0xf803;

/* ---- RBBM 性能计数 / QoS / GBIF ---- */
constexpr UINT32 kRbbmGbifClientQosCntl     = 0x011;   /* A6XX_RBBM_GBIF_CLIENT_QOS_CNTL */
constexpr UINT32 kRbbmPerfctrCntl           = 0x500;
constexpr UINT32 kRbbmPerfctrGpuBusyMasked  = 0x50b;   /* A6XX_RBBM_PERFCTR_GPU_BUSY_MASKED */
constexpr UINT32 kGbifQsbSide0              = 0x3c03;  /* ..0x3c06 = SIDE0..3 */
constexpr UINT32 kGbifQsbSide3              = 0x3c06;

/* ---- UCHE（L2） ---- */
constexpr UINT32 kUcheModeCntl        = 0x0e01;
constexpr UINT32 kUcheWriteRangeMax   = 0x0e05;   /* 64 位 */
constexpr UINT32 kUcheWriteThruBase   = 0x0e07;   /* 64 位 */
constexpr UINT32 kUcheTrapBase        = 0x0e09;   /* 64 位 */
/* **不要写** A6XX_UCHE_GMEM_RANGE_MIN/MAX(0x0E0B/0x0E0D)：A650 是 0-based GMEM
 * （ADRENO_6XX_GEN3，MSM_PARAM_GMEM_BASE = 0），Linux a6xx_hw_init 在 a650_family
 * 上显式跳过这两条（J716fA650Cp.c:409-411 同）。 */
constexpr UINT32 kUcheCacheWays       = 0x0e17;
constexpr UINT32 kUcheFilterCntl      = 0x0e18;
constexpr UINT32 kUcheClientPf        = 0x0e19;

/* ---- 各块地址模式/UBWC（写 1 = AddrMode 生效） ----
 * 12 项列表与参考实现 J716fA650Cp.c:372-376 逐项一致。 */
constexpr UINT32 kAddrModeCntl0      = 0x0842;
constexpr UINT32 kAddrModeCntl1      = 0x0c01;
constexpr UINT32 kAddrModeCntl2      = 0x8601;
constexpr UINT32 kAddrModeCntl3      = 0x8e05;
constexpr UINT32 kAddrModeCntl4      = 0x9e01;
constexpr UINT32 kAddrModeCntl5      = 0xbe05;
constexpr UINT32 kAddrModeCntl6      = 0xa601;
constexpr UINT32 kAddrModeCntl7      = 0x9601;
constexpr UINT32 kAddrModeCntl8      = 0x0e00;
constexpr UINT32 kAddrModeCntl9      = 0xae01;
constexpr UINT32 kAddrModeCntl10     = 0xb601;
constexpr UINT32 kAddrModeCntl11     = 0xf810;
constexpr UINT32 kPcDbgEcoCntl       = 0x9e00;
/* UBWC 三件套：RB(0x8E08)=0x816、TPL1(0xB604)=0x6、SP(0xAE02)=0x26（HBB=16）。
 * 这三项同时在 CP_PROTECT 表里（NORDWR），CP 自己写不了它们。 */
constexpr UINT32 kRbNcModeCntl       = 0x8e08;
constexpr UINT32 kTpl1NcModeCntl     = 0xb604;
constexpr UINT32 kSpNcModeCntl       = 0xae02;
constexpr UINT32 kTpl1BicubicWeights0 = 0xb608;   /* ..0xB60C = WEIGHTS_0..4 */
constexpr UINT32 kTpl1BicubicWeights4 = 0xb60c;

/* ---- GMU 窗口（Window::Gmu）dword 偏移 ----
 * 基准换算：GMU 窗口基址 0x3D6A000（DTS qcom,gmu），GMU 寄存器的 dword 序号减去
 * gmu2gpu_offset = 0x1A800（kgsl_gmu.c:1345；A650Hwcg.h 注释已核算过同一关系）
 * 就是“在 Window::Gmu 里的 dword 序号”。本机例：0x23B0E - 0x1A800 = 0x930E。
 * 参考实现用字节偏移（J716fA650Cp.c:53-56 的 (0x930Eu * 4u) 一类），
 * 与 A650Hwcg.h 的 kSptpracClockControl = 0x080（= 0x1A880 - 0x1A800）同一坐标系。
 * 三个偏移都 < Window::Gmu 的映射长度 0x30000（A650PlatformData.cpp:39）。 */
constexpr UINT32 kGmuAoGmuCxBusyMask = 0x930e;   /* A6XX_GPU_GMU_AO_GMU_AO_CX_BUSY_MASK  0x23B0E */
constexpr UINT32 kGmuPwrCntEnable    = 0x5040;   /* J716fA650Cp.c:54 A650_GMU_PWR_CNT_ENABLE */
constexpr UINT32 kGmuPwrCntSel0      = 0x5041;   /* J716fA650Cp.c:55 A650_GMU_PWR_CNT_SEL_0 */
/* AHB fence：状态 bit0 = fenced，清位口 = STATUS+1 写 1
 * （参考实现 J716fGpuProbe.cpp:899-906 kmdFenceStatus：读 0x9313，清 0x9314 写 1）。
 * 0x9313*4 = 0x24C4C、0x9314*4 = 0x24C50，都在 0x30000 窗口内。 */
constexpr UINT32 kGmuAhbFenceStatus  = 0x9313;   /* A6XX_GPU_GMU_CX_GMU_AHB_FENCE_STATUS */
constexpr UINT32 kGmuAhbFenceClear   = 0x9314;   /* A6XX_GMU_CX_AHB_FENCE_CLEAR */

} // namespace regs
} // namespace dagu_gpu
#endif

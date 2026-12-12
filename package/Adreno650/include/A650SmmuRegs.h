/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650（SMMU-500 / qsmmuv500）寄存器偏移与位定义的**唯一**来源。
 *
 * GAP-22 Phase 1 之前，0x8058 / 0x8060 / 0x1000 / 0x8000 / 0x1800 这类裸数字散落在
 * A650Smmu.cpp、A650Cp.cpp、A650GmuColdStart.cpp 三处。双 context bank 拆分后，
 * 每个 CB 相对偏移都要有两份实例（CB0 = base+0x8000、CB1 = base+0x9000），
 * 裸数字写法必然会在其中一处写错，而且错的那一处不会编译失败、只会静默读错寄存器。
 * 所以：**所有** SMMU 偏移/位定义只留在这里，调用方一律用 SmmuCbOffset(bank) 之类的
 * 函数与具名常量。
 *
 * 来源：vendor arm-smmu-regs.h（refs/dagu/Xiaomi_Kernel_OpenSource/drivers/iommu/
 *       arm-smmu-regs.h）与 ARM SMMU-500 架构手册。
 *
 * 布局（与同型机真机实测一致）：
 *   GR0    = base + 0x0000    全局控制/中断/故障状态、SMR[]/S2CR[]
 *   GR1    = base + 0x1000    每 bank 一个 32-bit 槽：CBAR(n) = GR1 + 4n
 *                             CBA2R(n) = GR1 + 0x800 + 4n
 *   CB(n)  = base + 0x8000 + n * 0x1000   每 bank 4 KiB 的页表/翻译寄存器块
 */
#ifndef DAGU_GPU_A650_SMMU_REGS_H
#define DAGU_GPU_A650_SMMU_REGS_H
#include "types.h"

namespace dagu_gpu {

/* ---- 分页基址与 bank 步长 ------------------------------------------------ */
inline constexpr UINT32 kSmmuGr0 = 0x0000u;
inline constexpr UINT32 kSmmuGr1 = 0x1000u;
inline constexpr UINT32 kSmmuCbBase = 0x8000u;
inline constexpr UINT32 kSmmuCbStride = 0x1000u;

/* 第 cb 个 context bank 的寄存器块基址（cb 从 0 起）。 */
inline constexpr UINT32 SmmuCbOffset(UINT32 cb) { return kSmmuCbBase + cb * kSmmuCbStride; }
/* CBAR(cb)：GR1 + 4*cb */
inline constexpr UINT32 SmmuCbarOffset(UINT32 cb) { return kSmmuGr1 + cb * 4u; }
/* CBA2R(cb)：GR1 + 0x800 + 4*cb */
inline constexpr UINT32 SmmuCba2rOffset(UINT32 cb) { return kSmmuGr1 + 0x800u + cb * 4u; }

/* ---- GR0 全局寄存器（绝对偏移，已含 kSmmuGr0） --------------------------- */
inline constexpr UINT32 kSmmuSCr0 = kSmmuGr0 + 0x00u;   /* SMMU_sCR0 */
inline constexpr UINT32 kSmmuSAcr = kSmmuGr0 + 0x10u;   /* SMMU_sACR */
inline constexpr UINT32 kSmmuId0 = kSmmuGr0 + 0x20u;
inline constexpr UINT32 kSmmuId1 = kSmmuGr0 + 0x24u;
inline constexpr UINT32 kSmmuId2 = kSmmuGr0 + 0x28u;
inline constexpr UINT32 kSmmuGfsr = kSmmuGr0 + 0x48u;   /* 全局故障状态（粘滞） */
inline constexpr UINT32 kSmmuTlbiallNsnh = kSmmuGr0 + 0x68u;
inline constexpr UINT32 kSmmuTlbiallH = kSmmuGr0 + 0x6cu;
inline constexpr UINT32 kSmmuSmrBase = kSmmuGr0 + 0x800u;    /* SMR(n)  = base + 4n */
inline constexpr UINT32 kSmmuS2crBase = kSmmuGr0 + 0xc00u;   /* S2CR(n) = base + 4n */

/* ---- sACR / sCR0 位 ------------------------------------------------------ */
inline constexpr UINT32 kSmmuAcrCacheLock = 1u << 26;

inline constexpr UINT32 kSmmuScr0ClientPd = 1u << 0;
inline constexpr UINT32 kSmmuScr0Gfre = 1u << 1;
inline constexpr UINT32 kSmmuScr0Gfie = 1u << 2;
inline constexpr UINT32 kSmmuScr0GcfgFre = 1u << 4;
inline constexpr UINT32 kSmmuScr0GcfgFie = 1u << 5;
inline constexpr UINT32 kSmmuScr0VmidPne = 1u << 11;
inline constexpr UINT32 kSmmuScr0Ptm = 1u << 12;
inline constexpr UINT32 kSmmuScr0Fb = 1u << 13;
inline constexpr UINT32 kSmmuScr0BsuMask = 3u << 14;
inline constexpr UINT32 kSmmuScr0ShcfgMask = 3u << 22;
inline constexpr UINT32 kSmmuScr0ShcfgNsh = 3u << 22;

/* ---- ID 寄存器位 --------------------------------------------------------- */
inline constexpr UINT32 kSmmuId0Exids = 1u << 8;    /* EXIDS：支持 EXIDVALID */
inline constexpr UINT32 kSmmuId0NumsmrgMask = 0xffu; /* SMR 个数（不是 n-1） */
inline constexpr UINT32 kSmmuId1NumcbMask = 0xffu;   /* context bank 个数 */

/* ---- CB 相对偏移（相对 SmmuCbOffset(cb)） -------------------------------- */
inline constexpr UINT32 kCbSctlr = 0x00u;
inline constexpr UINT32 kCbActlr = 0x04u;
inline constexpr UINT32 kCbTcr2 = 0x10u;
inline constexpr UINT32 kCbTtbr0Lo = 0x20u;
inline constexpr UINT32 kCbTtbr0Hi = 0x24u;
inline constexpr UINT32 kCbTtbr1Lo = 0x28u;
inline constexpr UINT32 kCbTtbr1Hi = 0x2cu;
inline constexpr UINT32 kCbTcr = 0x30u;
inline constexpr UINT32 kCbMair0 = 0x38u;
inline constexpr UINT32 kCbMair1 = 0x3cu;
inline constexpr UINT32 kCbFsr = 0x58u;      /* 粘滞、W1C */
inline constexpr UINT32 kCbFarLo = 0x60u;
inline constexpr UINT32 kCbFarHi = 0x64u;
inline constexpr UINT32 kCbFsynr0 = 0x68u;
inline constexpr UINT32 kCbTlbiasid = 0x610u;
inline constexpr UINT32 kCbTlbiall = 0x618u;  /* ARM_SMMU_CB_S1_TLBIALL */
/* VA 级 TLBI（ARM SMMU-500 的 stage-1 VA 失效对）：
 *   S1_TLBIVA  (0x600) —— 非叶子/单条 VA 失效形式；
 *   S1_TLBIVAL (0x620) —— 叶子（valid=1 的 L3 描述符）VA 失效形式，与 Linux
 *                        arm-smmu.c 的 arm_smmu_tlb_inv_range_s1(leaf=1) 同一个寄存器。
 * 两者都按 64-bit 值编码：ASID 在 [63:48]、VA[63:12] 在 [51:0]，写的时候必须拆成
 * lo/hi 两次 32-bit 访问（本驱动的 io_.Write 只有 32-bit 口）。
 * 只做 VA 级失效才能避免"某个进程撤销 4 KiB 映射 → 全 bank TLBIASID → 63 个进程
 * 一起重走表"的放大效应（P0 性能项）。 */
inline constexpr UINT32 kCbTlbiva = 0x600u;   /* ARM_SMMU_CB_S1_TLBIVA */
inline constexpr UINT32 kCbTlbival = 0x620u;  /* ARM_SMMU_CB_S1_TLBIVAL */
inline constexpr UINT32 kCbTlbsync = 0x7f0u;
inline constexpr UINT32 kCbTlbstatus = 0x7f4u;
/* CB 上的 64-bit 寄存器都是 lo/hi 两个相邻 32-bit 口（TTBR0 = 0x20/0x24）。
 * TLBIVA/TLBIVAL 同样是 64-bit 语义，hi 半字就在 lo+4。 */
inline constexpr UINT32 kCbReg64Hi = 0x4u;

/* ---- CB 常用值（与 ArmSmmu4K kit / 同型机真机工作实现逐位一致） ---------- */
inline constexpr UINT32 kCbActlrCpre = 1u << 1;          /* MMU-500 errata 841119/826419 */
inline constexpr UINT32 kCbTlbstatusSactive = 1u << 0;   /* 1 = TLBI 仍在进行 */
/* CBAR：Type=1（S1_TRANS_S2_BYPASS）、BPSHCFG=NSH、S1_MEMATTR=0xF */
inline constexpr UINT32 kCbarStage1Bypass = 0x0001f300u;
inline constexpr UINT32 kCba2rVa64 = 1u;                 /* 输出地址 AArch64 */
/* TCR2：ASID 16-bit（bit20）+ PS=36（bits[18:16]=1） */
inline constexpr UINT32 kTcr2Asid16Ps36 = 0x00038011u;
/* TCR：TG0=4K、T0SZ=32、SH0=outer、IRGN0=ORGN0=NC、EPD1=1 */
inline constexpr UINT32 kTcrStage1Va32 = 0x80802020u;
/* MAIR0 小端字节序：Attr0 = 0x44 Normal NC、Attr1 = 0xFF Normal WB-RWA */
inline constexpr UINT32 kMair0NcWb = 0x0000ff44u;
/* SCTLR：M|TRE|AFE|CFIE|CFRE|HUPCF|ASIDPNE，CFCFG=0（no-stall） */
inline constexpr UINT32 kSctlrStage1Enable = 0x00001167u;

/* ---- bank 编号（Phase 1 固定分配） -------------------------------------- */
/* 流路由（对照 vendor DT kona-gpu.dtsi 的 <&kgsl_smmu id mask>）：
 *   CB0：SMR {id=0, mask=0x401} → 覆盖 0/1/0x400/0x401；SMR {id=2, mask=0x400} → 2/0x402
 *   CB1：SMR {id=4, mask=0x400} → 4/0x404；            SMR {id=5, mask=0x400} → 5/0x405
 *        （未拆分/回退单 CB0 时这两条也落到 CB0。）
 * 0x400 是 TBU1 选择位：硬件用 MASK 做"比较时忽略该位"，所以 2/0x402、4/0x404
 * 这类原先漏登记的变体现在被同一条 SMR 覆盖，槽位从 6 条降到 4 条（余 2 槽 FAULT）。 */
inline constexpr UINT32 kSmmuCbGpu = 0u;   /* GPU/CP 侧流：{0,0x401}、{2,0x400} */
inline constexpr UINT32 kSmmuCbGmu = 1u;   /* GMU 侧流：{4,0x400}、{5,0x400}（split 时） */

} // namespace dagu_gpu
#endif

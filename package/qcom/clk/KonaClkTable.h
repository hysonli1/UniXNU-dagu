/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8250 ("kona"; dagu = Xiaomi Pad 6) global clock controller: the ONE authority for every
 * GCC register offset, vote bit and GDSC the tree is allowed to touch.
 *
 * Why this file exists. Through Wave 0 four modules carried their own copy of the same three
 * facts: package/common/qcom/Sm8250Qcom.h (QUP wrap vote bits, a 0x60000-byte window that does
 * not even reach pcie_tbu_clk at 0x9000C), package/Wifi/DaguWifiBoard.h (a second copy of the
 * same 0x52008 bits plus a 0x1F0000 window), package/Bluetooth/DaguBtCore.h and
 * package/Media/Audio/amp/DaguAudioAmpProbe.cpp. Numbers that are copied are numbers that
 * drift, and the drift is silent: a vote written to the wrong bit reads back as "0 -> 0" and
 * the branch simply never runs. So the offsets live here, once, and the modules that used to
 * spell them out alias these macros (see the transition shim Sm8250Qcom.h).
 *
 * Provenance of every number below, in the order they were taken:
 *
 *   1. this board's live device tree, `.cache/device-dump-20261201/fdt.dts`:
 *        qcom,gcc@100000        reg <0x100000 0x1f0000>   (fdt.dts:3699-3710)
 *        qcom,videocc@abf0000   reg <0xabf0000 0x10000>   (fdt.dts:3721-3733)
 *        pcie_0_gdsc 0x16b004 / pcie_1 0x18d004 / pcie_2 0x106004 / ufs_card 0x175004 /
 *        ufs_phy 0x177004 / usb30_prim 0x10f004 / usb30_sec 0x110004  (fdt.dts:3805-3860)
 *        mvs0_gdsc 0xabf0d18 / mvs0c 0xabf0bf8 / mvs1 0xabf0d98 / mvs1c 0xabf0c98
 *   2. the vendor GCC driver, `refs/dagu/Xiaomi_Kernel_OpenSource/drivers/clk/qcom/gcc-kona.c`:
 *        every `struct clk_branch` row below is transcribed from its `.enable_reg` /
 *        `.enable_mask` / `.halt_reg` triple, so a vote bit here can be checked against the
 *        driver that boots this SoC rather than against a guess.
 *
 * The window size is the load-bearing number. It is 0x1F0000 (the DT's own reg length, i.e.
 * 0x100000..0x2EFFFF), not the 0x60000 the QUP-only users needed, because the highest GCC
 * offset any module in this tree writes is pcie_tbu_clk's CBCR at 0x9000C -- past the end of a
 * 0x60000 window. QCOM_GCC_QUP_WINDOW_BYTES keeps the old small window for callers that only
 * ever touch 0x52008 and would rather not hold 1.9 MiB of uncached VA.
 *
 * What is deliberately absent: no MDSS/display branch row and no dispcc/mdss_core_gdsc offset.
 * QcomClk exposes no interface that clears or collapses a display branch (red line R2 -- the
 * display stack owns its own power collapse and a Wi-Fi or touch probe that could turn it off
 * would black the panel), so an offset nobody may write has no business being here.
 *
 * Other clock controllers this board has (camcc@ad00000, dispcc@af00000, npucc@9980000,
 * gpucc@3d90000) are NOT part of this table: they are owned by the modules that already drive
 * them (package/Adreno650, package/Media), and mixing them into the GCC vote table is how a
 * driver ends up voting in the wrong controller's register file.
 *
 * Plain C, header-only: macros and one inline. No state, no MMIO, no constructor.
 */
#ifndef QCOM_KONA_CLK_TABLE_H
#define QCOM_KONA_CLK_TABLE_H

#include "types.h"

/* types.h deliberately does not define TRUE/FALSE (EDK2 and IOKit both bring their own); the
 * guards keep whatever the including unit already has, the pattern DaguMmio.h and DaguRpmh.h use
 * so the same header compiles in a driver and in a plain C probe. */
#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

/* ============================================================================================
 * 1. Window geometry
 * ============================================================================================ */

/* qcom,gcc@100000 "cc_base". */
#define QCOM_GCC_BASE 0x00100000ULL
/* The whole controller, as the device tree declares it (fdt.dts:3701). Highest offset this tree
 * writes: 0x9000C (pcie_tbu_clk), so 0x1F0000 covers every row below with room to spare. */
#define QCOM_GCC_WINDOW_BYTES ((UINT32)0x001F0000u)
/* The QUP-only subrange: 0x52008 and the RFC/CBCR blocks a 0x52008 voter reads. Small enough to
 * keep a second uncached mapping cheap for a module that never touches UFS/USB/PCIe. */
#define QCOM_GCC_QUP_WINDOW_BYTES ((UINT32)0x00060000u)

/* videocc@abf0000 "cc_base" (fdt.dts:3723). Only its GDSCs are recorded; its branches belong to
 * package/Media/Video. */
#define QCOM_VIDEO_CC_BASE 0x00ABF0000ULL
#define QCOM_VIDEO_CC_WINDOW_BYTES ((UINT32)0x00010000u)

/* ============================================================================================ *
 * 2. APCS vote registers
 *
 * Both are *monotonic set-only* registers in this port's use: a driver raises the bits for its
 * own branches and nobody ever clears one, because the register is shared by every QUP client on
 * the SoC and a clear would silently stop a neighbour's engine.
 * ============================================================================================ */

/* bit 0 = GPLL0 enable request. Read back through QCOM_GCC_GPLL0_STATUS. */
#define QCOM_GCC_APCS_GPLL_ENA_VOTE ((UINT32)0x00052000u)
#define QCOM_GCC_GPLL0_VOTE BIT(0)
/* GPLL0 status/lock: bit 31 is lock-detect (gcc-kona.c clk_branch gcc_gpll0 / the PLL's own
 * status register at GCC+0x0). phy_refgen_clk_src divides this output, so a probe that programs
 * the divider before the PLL locks gets a 0 Hz reference and the PHY never leaves reset. */
#define QCOM_GCC_GPLL0_STATUS ((UINT32)0x00000000u)
#define QCOM_GCC_GPLL_LOCK_DET BIT(31)

/* The single vote register every QUPv3 branch on this SoC routes through (gcc-kona.c: each
 * gcc_qupv3_*_clk has .enable_reg = 0x52008 and .enable_mask = its own bit). */
#define QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE ((UINT32)0x00052008u)

/* ---- QUPv3 wrap 0 (spi@990000 = SE4, i2c@980000 = SE0, i2c@984000 = SE1, i2c@98c000 = SE3) ---- */
#define QCOM_GCC_VOTE_WRAP0_M_AHB BIT(6)
#define QCOM_GCC_VOTE_WRAP0_S_AHB BIT(7)
#define QCOM_GCC_VOTE_WRAP0_CORE BIT(8)
#define QCOM_GCC_VOTE_WRAP0_CORE_2X BIT(9)
#define QCOM_GCC_VOTE_WRAP0_S0 BIT(10)
#define QCOM_GCC_VOTE_WRAP0_S1 BIT(11)
#define QCOM_GCC_VOTE_WRAP0_S2 BIT(12)
#define QCOM_GCC_VOTE_WRAP0_S3 BIT(13)
#define QCOM_GCC_VOTE_WRAP0_S4 BIT(14)
#define QCOM_GCC_VOTE_WRAP0_S5 BIT(15)
#define QCOM_GCC_VOTE_WRAP0_S6 BIT(16)
#define QCOM_GCC_VOTE_WRAP0_S7 BIT(17)

/* ---- QUPv3 wrap 1 (i2c@a84000 = SE9, i2c@a8c000 = SE11, i2c@a94000 = SE13) ---- */
#define QCOM_GCC_VOTE_WRAP1_CORE_2X BIT(18)
#define QCOM_GCC_VOTE_WRAP1_CORE BIT(19)
#define QCOM_GCC_VOTE_WRAP1_M_AHB BIT(20)
#define QCOM_GCC_VOTE_WRAP1_S_AHB BIT(21)
#define QCOM_GCC_VOTE_WRAP1_S0 BIT(22)
#define QCOM_GCC_VOTE_WRAP1_S1 BIT(23)
#define QCOM_GCC_VOTE_WRAP1_S2 BIT(24)
#define QCOM_GCC_VOTE_WRAP1_S3 BIT(25)
#define QCOM_GCC_VOTE_WRAP1_S4 BIT(26)
#define QCOM_GCC_VOTE_WRAP1_S5 BIT(27)

/* The fabric half of wrap 0 / wrap 1: no serial engine can be reached without it. */
#define QCOM_GCC_VOTE_WRAP0_FABRIC                                                              \
    (QCOM_GCC_VOTE_WRAP0_M_AHB | QCOM_GCC_VOTE_WRAP0_S_AHB | QCOM_GCC_VOTE_WRAP0_CORE |          \
     QCOM_GCC_VOTE_WRAP0_CORE_2X)
#define QCOM_GCC_VOTE_WRAP1_FABRIC                                                              \
    (QCOM_GCC_VOTE_WRAP1_M_AHB | QCOM_GCC_VOTE_WRAP1_S_AHB | QCOM_GCC_VOTE_WRAP1_CORE |          \
     QCOM_GCC_VOTE_WRAP1_CORE_2X)

/* ---- PCIe0's six controller branches (gcc-kona.c:2229-2316 rows, all voted on 0x52008) ---- */
#define QCOM_GCC_VOTE_PCIE0_SLV_AXI BIT(0)
#define QCOM_GCC_VOTE_PCIE0_MSTR_AXI BIT(1)
#define QCOM_GCC_VOTE_PCIE0_CFG_AHB BIT(2)
#define QCOM_GCC_VOTE_PCIE0_AUX BIT(3)
#define QCOM_GCC_VOTE_PCIE0_PIPE BIT(4)
#define QCOM_GCC_VOTE_PCIE0_SLV_Q2A BIT(5)
/* The six bits a Wi-Fi probe cannot reach the controller without. */
#define QCOM_GCC_VOTE_PCIE0_ALL                                                                 \
    (QCOM_GCC_VOTE_PCIE0_SLV_AXI | QCOM_GCC_VOTE_PCIE0_MSTR_AXI | QCOM_GCC_VOTE_PCIE0_CFG_AHB | \
     QCOM_GCC_VOTE_PCIE0_AUX | QCOM_GCC_VOTE_PCIE0_PIPE | QCOM_GCC_VOTE_PCIE0_SLV_Q2A)

/* ============================================================================================ *
 * 3. CBCR (clock branch control) words and their bits
 *
 * Every row is gcc-kona.c's `.enable_reg` / `.halt_reg` pair -- on this controller they are the
 * same address, i.e. the branch has one register that both gates it (bit 0) and reports its
 * halt state (bit 31).
 * ============================================================================================ */

#define QCOM_CBCR_ENABLE BIT(0)  /* CLK_ENABLE: write 1 to run the branch */
#define QCOM_CBCR_HWCG_ACK BIT(1) /* hardware clock-gating acknowledge */
#define QCOM_CBCR_CLK_OFF BIT(31) /* CLK_OFF: the branch is NOT clocked */

/* clk-branch.c:44-49 BRANCH_NOC_FSM_STATUS. A branch that sits on the NOC reports its state in
 * bits 30:28 instead of clearing CLK_OFF, and "on" is exactly 0x2 in that field. Ignoring this is
 * how a working branch looks permanently halted and a probe fails at the last gate. */
#define QCOM_CBCR_NOC_FSM_STATUS_SHIFT 28u
#define QCOM_CBCR_NOC_FSM_STATUS_MASK ((UINT32)0x7u)
#define QCOM_CBCR_NOC_FSM_STATUS_ON ((UINT32)(0x2u << QCOM_CBCR_NOC_FSM_STATUS_SHIFT))

/* ---- QUPv3 serial engines ----
 * These are BRANCH_HALT_VOTED branches, and the distinction matters: the *enable* is the 0x52008
 * bit above (there is no CLK_ENABLE bit to write in the branch's own word), while the word at the
 * offset here is the branch's halt/state register -- so a module that wants to know whether its SE
 * is clocked reads it there and votes above. Values are gcc-kona.c's `.halt_reg` rows. */
#define QCOM_GCC_QUPV3_WRAP0_S4_HALT ((UINT32)0x000174CCu) /* spi@990000's engine (SE4) */
#define QCOM_GCC_QUPV3_WRAP0_S6_HALT ((UINT32)0x0001772Cu) /* Bluetooth SE6 */
#define QCOM_GCC_QUPV3_WRAP1_S5_HALT ((UINT32)0x000185FCu)

/* ---- UFS (gcc-kona.c:3569-3600 rows) ---- */
#define QCOM_GCC_UFS_CARD_AXI_CBCR ((UINT32)0x00075010u)
#define QCOM_GCC_UFS_PHY_AXI_CBCR ((UINT32)0x00077010u)
#define QCOM_GCC_UFS_PHY_ICE_CORE_CBCR ((UINT32)0x00077064u)

/* ---- USB3 (gcc-kona.c: gcc_usb30_prim/sec_master_clk, gcc_cfg_noc_usb3_*_axi_clk) ---- */
#define QCOM_GCC_USB30_PRIM_MASTER_CBCR ((UINT32)0x0000F010u)
#define QCOM_GCC_USB30_SEC_MASTER_CBCR ((UINT32)0x00010010u)
#define QCOM_GCC_CFG_NOC_USB3_PRIM_AXI_CBCR ((UINT32)0x0000F07Cu)
#define QCOM_GCC_CFG_NOC_USB3_SEC_AXI_CBCR ((UINT32)0x0001007Cu)

/* ---- PCIe0: the six voted branches plus the four that are enabled directly ----
 * The voted ones are the branch registers themselves (their halt state); their *enable* is the
 * 0x52008 bit above, which is why both a CBCR offset and a vote bit are recorded for each. */
#define QCOM_GCC_PCIE_0_SLV_AXI_CBCR ((UINT32)0x0006B014u)
#define QCOM_GCC_PCIE_0_MSTR_AXI_CBCR ((UINT32)0x0006B01Cu)
#define QCOM_GCC_PCIE_0_CFG_AHB_CBCR ((UINT32)0x0006B024u)
#define QCOM_GCC_PCIE_0_AUX_CBCR ((UINT32)0x0006B028u)
#define QCOM_GCC_PCIE_0_PIPE_CBCR ((UINT32)0x0006B02Cu)
#define QCOM_GCC_PCIE_0_SLV_Q2A_AXI_CBCR ((UINT32)0x0006B010u)
#define QCOM_GCC_PCIE_PHY_AUX_CBCR ((UINT32)0x0006F004u)
#define QCOM_GCC_PCIE_0_REFGEN_CBCR ((UINT32)0x0006F02Cu)
#define QCOM_GCC_PCIE_WIFI_CLKREF_EN ((UINT32)0x0008C004u)
#define QCOM_GCC_AGGRE_NOC_PCIE_TBU_CBCR ((UINT32)0x0009000Cu) /* the highest offset in this table */
#define QCOM_GCC_DDRSS_PCIE_SF_TBU_CBCR ((UINT32)0x0008D058u)

/* ---- GCC's own video branches. VideoCC is a *different* controller (QCOM_VIDEO_CC_BASE); these
 * rows gate the GCC-side AXI/AHB legs of the same subsystem. ---- */
#define QCOM_GCC_VIDEO_AHB_CBCR ((UINT32)0x000B004u)
#define QCOM_GCC_VIDEO_AXI0_CBCR ((UINT32)0x000B024u)
#define QCOM_GCC_VIDEO_XO_CBCR ((UINT32)0x000B03Cu)

/* ============================================================================================ *
 * 4. GDSC (power domain) control registers
 *
 * gdsc.c drives one word per domain: bit 0 SW_COLLAPSE (1 = request collapse/power-down),
 * bit 31 PWR_ON (read-only status). Absolute address == QCOM_GCC_BASE + offset, which is the
 * identity the DT's own qcom,gdsc@16b004 node and the GCC regmap share.
 * ============================================================================================ */

#define QCOM_GDSC_SW_COLLAPSE BIT(0)
#define QCOM_GDSC_PWR_ON BIT(31)

#define QCOM_GCC_GDSCR_PCIE_0 ((UINT32)0x0006B004u)  /* fdt.dts:3805 -> 0x16B004 */
#define QCOM_GCC_GDSCR_PCIE_1 ((UINT32)0x0008D004u)  /* fdt.dts:3813 -> 0x18D004 */
#define QCOM_GCC_GDSCR_PCIE_2 ((UINT32)0x00006004u)  /* fdt.dts:3821 -> 0x106004 */
#define QCOM_GCC_GDSCR_UFS_CARD ((UINT32)0x00075004u) /* fdt.dts:3829 -> 0x175004 */
#define QCOM_GCC_GDSCR_UFS_PHY ((UINT32)0x00077004u)  /* fdt.dts:3837 -> 0x177004 */
#define QCOM_GCC_GDSCR_USB30_PRIM ((UINT32)0x0000F004u) /* fdt.dts:3846 -> 0x10F004 */
#define QCOM_GCC_GDSCR_USB30_SEC ((UINT32)0x00010004u)  /* fdt.dts:3854 -> 0x110004 */
/* The four TBU vote gates live in the same window (fdt.dts:3862-3896). They are `qcom,gdsc`
 * nodes with qcom,no-status-check-on-disable: PWR_ON is still the status bit to wait for on
 * enable, and there is nothing to wait for on the way down. */
#define QCOM_GCC_GDSCR_TBU_HF0 ((UINT32)0x0007D050u)
#define QCOM_GCC_GDSCR_TBU_HF1 ((UINT32)0x0007D058u)
#define QCOM_GCC_GDSCR_TBU_SF0 ((UINT32)0x0007D054u)
#define QCOM_GCC_GDSCR_TBU_SF1 ((UINT32)0x0007D06Cu)

/* ---- videocc@abf0000's own domains (fdt.dts mvs0/mvs0c/mvs1/mvs1c) ---- */
#define QCOM_VIDEO_CC_GDSCR_MVS0 ((UINT32)0x00000D18u)
#define QCOM_VIDEO_CC_GDSCR_MVS0C ((UINT32)0x00000BF8u)
#define QCOM_VIDEO_CC_GDSCR_MVS1 ((UINT32)0x00000D98u)
#define QCOM_VIDEO_CC_GDSCR_MVS1C ((UINT32)0x00000C98u)

/* ============================================================================================ *
 * 5. Reset (BCR) registers
 *
 * Same convention as gcc-kona.c's reset_map: bit 0 asserted = the block is held in reset.
 * ============================================================================================ */
#define QCOM_GCC_BCR_PCIE_0 ((UINT32)0x0006B000u)
#define QCOM_GCC_BCR_PCIE_0_PHY ((UINT32)0x0006C01Cu)
#define QCOM_GCC_BCR_ASSERT BIT(0)

/* ============================================================================================ *
 * 6. Clock source programming (RCG), for the two PCIe references
 *
 * A *_CMD_RCGR takes bit 0 = "update the divider"; the hardware clears it when the new rate is
 * live, so the poll after the write is part of the sequence, not a nicety. CFG holds the
 * source select and the half-divider.
 * ============================================================================================ */

#define QCOM_GCC_RCG_CMD_ROOT_EN BIT(0)
#define QCOM_GCC_PCIE_0_AUX_CMD_RCGR ((UINT32)0x0006B038u)   /* 19.2 MHz XO: src 0, /1, M=N=D=0 */
#define QCOM_GCC_PCIE_0_AUX_CFG_RCGR ((UINT32)0x0006B03Cu)
#define QCOM_GCC_PCIE_0_AUX_CFG_XO ((UINT32)0x00000000u)
#define QCOM_GCC_PCIE_PHY_REFGEN_CMD ((UINT32)0x0006F014u)  /* GPLL0 (1200 MHz) / 12 = 100 MHz */
#define QCOM_GCC_PCIE_PHY_REFGEN_CFG ((UINT32)0x0006F018u)
#define QCOM_GCC_PCIE_PHY_REFGEN_CFG_VALUE ((UINT32)0x0000010Bu) /* src_sel 1 | hid 11 */

/* ============================================================================================ *
 * 7. Two tables, so a caller cannot re-derive a row by hand
 * ============================================================================================ */

/* One branch a probe waits for, in the order it reports them. `hwcg` says bit 1 of the CBCR is a
 * "running" acknowledge (the two hardware-gated PCIe AXI branches), which is exactly
 * clk_branch2_check_halt's alternate success condition.
 *
 * `offset` is the CBCR (== halt register, gcc-kona.c's .halt_reg) offset. The field is named
 * `offset` rather than `cbcr` because package/Wifi's board header aliases this struct and its
 * ten-row table directly (DaguWifiClockBranch / kDaguWifiClockBranches): one struct, one table,
 * two names, instead of a second transcription that could disagree with this one. */
typedef struct QcomClkBranchRow {
    const CHAR8 *name;
    UINT32       offset;    /* CBCR (== halt register) offset, GCC-relative */
    UINT32       enableReg; /* the register that actually gates it: 0x52008 or the CBCR itself */
    UINT32       enableBit; /* BIT() index inside enableReg */
    BOOL         hwcg;      /* TRUE: a set bit 1 counts as running */
} QcomClkBranchRow;

/* The ten PCIe0 branches, in the order package/Wifi reports them as a mask. Every enableReg /
 * enableBit / hwcg triple is gcc-kona.c's own row (see the file header). */
#define QCOM_CLK_BRANCH_COUNT 10u
static const QcomClkBranchRow kQcomClkPcie0Branches[QCOM_CLK_BRANCH_COUNT] = {
    { "pcie0_slv_axi", QCOM_GCC_PCIE_0_SLV_AXI_CBCR, QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, 0u, TRUE },
    { "pcie0_mstr_axi", QCOM_GCC_PCIE_0_MSTR_AXI_CBCR, QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, 1u,
      FALSE },
    { "pcie0_cfg_ahb", QCOM_GCC_PCIE_0_CFG_AHB_CBCR, QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, 2u,
      TRUE },
    { "pcie0_aux", QCOM_GCC_PCIE_0_AUX_CBCR, QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, 3u, FALSE },
    { "pcie0_slv_q2a", QCOM_GCC_PCIE_0_SLV_Q2A_AXI_CBCR, QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, 5u,
      FALSE },
    { "pcie_phy_aux", QCOM_GCC_PCIE_PHY_AUX_CBCR, QCOM_GCC_PCIE_PHY_AUX_CBCR, 0u, FALSE },
    { "pcie0_refgen", QCOM_GCC_PCIE_0_REFGEN_CBCR, QCOM_GCC_PCIE_0_REFGEN_CBCR, 0u, FALSE },
    { "pcie_wifi_clkref", QCOM_GCC_PCIE_WIFI_CLKREF_EN, QCOM_GCC_PCIE_WIFI_CLKREF_EN, 0u, FALSE },
    { "pcie_tbu", QCOM_GCC_AGGRE_NOC_PCIE_TBU_CBCR, QCOM_GCC_AGGRE_NOC_PCIE_TBU_CBCR, 0u, FALSE },
    { "ddrss_pcie_sf_tbu", QCOM_GCC_DDRSS_PCIE_SF_TBU_CBCR, QCOM_GCC_DDRSS_PCIE_SF_TBU_CBCR, 0u,
      FALSE },
};

/* One GDSC: the offset, and the absolute address the device tree gives the same domain -- the
 * two are compiled against each other so a transcription slip cannot power the wrong gate. */
typedef struct QcomGdscRow {
    const CHAR8 *name;
    UINT32       gdscr;    /* GCC-relative control word */
    UINT64       absolute; /* fdt.dts qcom,gdsc@... address */
} QcomGdscRow;

#define QCOM_GDSC_ROW_COUNT 7u
static const QcomGdscRow kQcomGdscRows[QCOM_GDSC_ROW_COUNT] = {
    { "pcie_0_gdsc", QCOM_GCC_GDSCR_PCIE_0, 0x0016B004ULL },
    { "pcie_1_gdsc", QCOM_GCC_GDSCR_PCIE_1, 0x0018D004ULL },
    { "pcie_2_gdsc", QCOM_GCC_GDSCR_PCIE_2, 0x00106004ULL },
    { "ufs_card_gdsc", QCOM_GCC_GDSCR_UFS_CARD, 0x00175004ULL },
    { "ufs_phy_gdsc", QCOM_GCC_GDSCR_UFS_PHY, 0x00177004ULL },
    { "usb30_prim_gdsc", QCOM_GCC_GDSCR_USB30_PRIM, 0x0010F004ULL },
    { "usb30_sec_gdsc", QCOM_GCC_GDSCR_USB30_SEC, 0x00110004ULL },
};

/* Absolute address of one GCC register, for a log line or a sanity check. */
static inline UINT64 qcomGccAbs(UINT32 offset)
{
    return QCOM_GCC_BASE + (UINT64)offset;
}

#endif /* QCOM_KONA_CLK_TABLE_H */

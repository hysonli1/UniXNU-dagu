// SPDX-License-Identifier: BSD-2-Clause-Patent
// SM8250 (kona) GCC registers used by UFS.
//
// Values taken from the halt_reg (CBCR) of each branch in
// drivers/clk/qcom/gcc-sm8250.c, not from the SM8550 driver this file started as:
// every UFS branch sits 8 to 24 bytes lower on kona, so the SM8550 offsets would
// read and write the wrong registers. Physical windows confirmed from the tablet
// own device tree: gcc@100000 size 0x1f0000, ufshc@1d84000 size 0x3000.
#ifndef NATIVE_UFS_GCC_UFS_H
#define NATIVE_UFS_GCC_UFS_H

#define GCC_BASE                      0x00100000ULL
#define UFS_HC_BASE                   0x01d84000ULL
#define UFS_HC_SIZE                   0x3000ULL

// GDSCR: same offset on both SoCs.
#define GCC_UFS_PHY_GDSCR             0x77004

// SM8550 has a separate UFS MEM PHY GDSCR at 0x9e000; kona does not. The address
// still lands inside the GCC window, so the read is harmless; it just reports a
// register that has nothing to do with the PHY.
#define GCC_UFS_MEM_PHY_GDSCR         0x9e000

// Branch enable registers, SM8250 offsets.
#define GCC_UFS_PHY_AXI_ENABLE        0x77010
#define GCC_UFS_PHY_AHB_ENABLE        0x77018
#define GCC_UFS_PHY_TX_SYMBOL0_ENABLE 0x7701c
#define GCC_UFS_PHY_RX_SYMBOL0_ENABLE 0x77020
#define GCC_UFS_PHY_UNIPRO_CORE_ENABLE 0x7705c
#define GCC_UFS_PHY_ICE_CORE_ENABLE   0x77064
#define GCC_UFS_PHY_PHY_AUX_ENABLE    0x7709c
#define GCC_UFS_PHY_RX_SYMBOL1_ENABLE 0x770b8
// bus_aggr_clk: gcc_aggre_ufs_phy_axi_clk
#define GCC_AGGRE_UFS_PHY_AXI_ENABLE  0x770cc

#define GCC_UFS_BRANCH_ENABLE_BIT     0x1U

// gcc_ufs_phy_ahb_clk and gcc_aggre_ufs_phy_axi_clk set hwcg_bit=1 on this SoC too,
// so CLK_OFF=1 on an idle branch is normal.
#endif

// SPDX-License-Identifier: BSD-2-Clause-Patent
// Board hardware facts for the dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona",
// iPadOS 17.7.11-21H461) bare-metal DWC3 CDC-ACM debug console.
//
// Every constant here was read from *this* board's own trees, not carried over from the
// SM8250 reference: stock FDT (.cache/device-dump-20261201/fdt.dts) for the windows, and
// refs/dagu/{kernel_devicetree,kernel_build} for the register semantics:
//
//   ssusb@a600000          reg 0xa600000 0x100000, iommus <&apps_smmu 0x00 0x00>
//   hsphy@88e3000          "qcom,usb-hsphy-snps-femto", vdd/vdda18/vdda33 = pm8150_l5/l12/l2
//   ssphy@88e8000          vdd = pm8150_l18, core-supply = pm8150_l9
//   qcom,msm-eud@ff0000    reg 0x88e0000 0x2000 | 0x88e2000 0x1000, "qcom,secure-eud-en"
//   apps-smmu@15000000     reg 0x15000000 0x100000, "qcom,skip-init"
//   rsc@18200000           drv-0/1/2 0x18200000/0x18210000/0x18220000, tcs-offset 0xd00
//   reserved-memory@80860000  "qcom,cmd-db", 0x20000 bytes
//   qcom,msm-imem@146bf000  restart_reason@65c (0x77665500 = bootloader)
//   spmi@c440000           core 0xc440000 0x1100, chnls 0xc600000, obsrvr 0xe600000,
//                          cnfg 0xc40a000, qcom,ee = 0
//
// Two deliberate departures from the reference board (both explained at the definition):
//   1. 0x088e2000..0x088e2fff is never mapped. On this board that is EUD's "eud_mode_mgr2",
//      reached only through SCM IO (secure read/write), and the DT marks the EUD block
//      "qcom,secure-eud-en". The reference board mapped a non-secure eud_mode_mgr at
//      0x088e1000; here the whole 0x88e0000 0x2000 window belongs to the same secure node,
//      so the SW-attach pet is not available and is not attempted.
//   2. RPMh VRM requests carry millivolts, not microvolts. rpmh-regulator.c
//      (rpmh_regulator_vrm_set_voltage, refs/dagu/Xiaomi_Kernel_OpenSource) does
//      DIV_ROUND_UP(min_uv, 1000) before the vote, and get_voltage() multiplies by 1000.
//
// Nothing in this header touches hardware: the translation units map the windows and do
// their own read-modify-write.
#ifndef DAGU_USB_HW_H
#define DAGU_USB_HW_H

#include "types.h"

// ---------------------------------------------------------------------------------------------
// USB0 / SMMU / HS PHY / EUD geometry (stock dagu FDT, see the file header for the nodes).

// ssusb@a600000 -> reg[0] "core_base". The DWC3 controller, its QSCRATCH wrapper
// (core_base + 0xF8800) and the GSI register file all sit inside this 1 MiB window.
#define DAGU_USB0_CORE_BASE 0x0A600000ULL
#define DAGU_USB0_CORE_SIZE 0x00100000ULL
// ssusb@a600000 -> iommus = <&apps_smmu 0x00 0x00>: stream id 0, mask 0.
#define DAGU_USB0_SMMU_SID 0x0000u

// apps-smmu@15000000 -> reg[0] "base". 1 MiB covers the IDR/SMR/S2CR/CB registers and the
// 128-entry context-bank table this board's firmware leaves configured ("qcom,skip-init").
#define DAGU_APPS_SMMU_BASE 0x15000000ULL
#define DAGU_APPS_SMMU_SIZE 0x00100000ULL

// apps-smmu GR0 stream-mapping file (refs/dagu/Xiaomi_Kernel_OpenSource/drivers/iommu/
// arm-smmu-regs.h:108-116,130-166):
//   ARM_SMMU_GR0_IDR0 = 0x20, IDR1 = 0x24
//   ARM_SMMU_GR0_SMR(n)  = 0x800 + (n << 2)   SMR_VALID = BIT(31), MASK = bits[30:16], SID = bits[14:0]
//   ARM_SMMU_GR0_S2CR(n) = 0xc00 + (n << 2)   TYPE = bits[17:16] (0 trans, 1 bypass, 2 fault),
//                                             CBNDX = bits[7:0]
// The context-bank page arithmetic (a bank's page is (pages + bank) * 4 KiB, CBAR at +0x1000 and
// CBA2R at +0x1800 inside the GR1 half) is the one this driver already uses to reach the bypass
// bank; naming it here keeps the teardown readback and the restore from drifting from the writes.
#define DAGU_SMMU_IDR0 0x0020u
#define DAGU_SMMU_IDR1 0x0024u
#define DAGU_SMMU_SMR(n) (0x0800u + ((n) * 0x04u))
#define DAGU_SMMU_S2CR(n) (0x0C00u + ((n) * 0x04u))
#define DAGU_SMMU_SMR_VALID (1u << 31)
#define DAGU_SMMU_SMR_MASK_MASK 0x7FFFu
#define DAGU_SMMU_SID_MASK 0x7FFFu
#define DAGU_SMMU_S2CR_TYPE_MASK 0x3u
#define DAGU_SMMU_S2CR_CBNDX_MASK 0xFFu
#define DAGU_SMMU_CBAR(bank) (0x1000u + ((bank) * 0x04u))
#define DAGU_SMMU_CBA2R(bank) (0x1800u + ((bank) * 0x04u))
#define DAGU_SMMU_CB_PAGE(pages, bank) (((pages) + (bank)) * 0x1000u)

// hsphy@88e3000 -> reg[0] "hsusb_phy_base" 0x110 bytes. Map one page.
// NEVER map or read 0x088e2000..0x088e2fff: that is "eud_mode_mgr2" inside the
// qcom,secure-eud-en EUD node, reachable only through SCM IO and XPU-locked to this AP.
#define DAGU_HSPHY_BASE 0x088E3000ULL
#define DAGU_HSPHY_SIZE 0x00001000ULL
// The non-secure half of qcom,msm-eud@ff0000 is 0x88e0000..0x88e1fff ("eud_base"), and its
// only register this driver would want (CSR_EUD_EN at +0x1014, SW_ATTACH_DET at +0x1018)
// lives above the 0x2000 window, so the EUD block is not mapped at all. EUD being enabled is
// detected the way Linux does it: read the PHY's own eud_enable_reg (0x88e2000) — which we
// cannot do — so instead an enabled EUD shows up as a PHY that never leaves POR, and the
// bring-up reports it rather than fighting it.

// ---------------------------------------------------------------------------------------------
// RPMh: AOP cmd-db + the application processor's RSC drv-2 (stock dagu FDT).

// reserved-memory@80860000, compatible "qcom,cmd-db" (the AOP's resource database). Kept here as
// the board's DT fact; the window is mapped, validated and parsed by the shared RPMh module
// (package/common/qcom/DaguRpmh.h, dagu_qcom::kCmdDbPhys), never by this driver.
#define DAGU_CMD_DB_BASE 0x80860000ULL
#define DAGU_CMD_DB_SIZE 0x00020000ULL
// rsc@18200000 -> reg[2] "drv-2". qcom,drv-id = 2, so this is the DRV the AP drives.
#define DAGU_RSC_DRV_BASE 0x18220000ULL
#define DAGU_RSC_DRV_SIZE 0x00010000ULL
// rsc@18200000 -> qcom,tcs-offset = 0xd00 (rpmh-rsc.c adds it to the DRV base).
#define DAGU_RSC_TCS_OFFSET 0x0D00u
// qcom,tcs-config = <2 2 0 3 1 3 3 1>: ACTIVE_TCS 2 at slots 0 and 1, WAKE_TCS 3 at slot 2,
// SLEEP_TCS 3 at slot 5, CONTROL_TCS 1.
//
// There is deliberately NO "the console's Active TCS" constant here any more. v150 pinned USB
// to TCS 0 while Media/Audio pinned its ADSP vote to TCS 1: two slots, two hard-coded owners,
// and a third client (Media/Video's IRIS2 corners) with nowhere to go. Both Active slots are
// now leased per transaction by package/common/qcom/DaguRpmh.cpp, which also owns the register
// sequence -- so this driver has no TCS number at all.
//
// DRV_PRNT_CHLD_CONFIG (rpmh-rsc.c) is read back into the command level index, so a
// resource with no auxiliary level table still gets a legal index.
#define DAGU_RSC_DRV_CFG_OFF 0x0Cu
#define DAGU_RSC_NUM_TCS_SHIFT 6u
#define DAGU_RSC_NUM_TCS_MASK 0x3Fu

// ---------------------------------------------------------------------------------------------
// RPMh rail votes for USB0, derived from the regulator phandles in this board's own DT.
//
// The five supplies the two USB PHY nodes name, and the LDO behind each one (FDT
// /soc/rsc@18200000/rpmh-regulator-ldoaN/regulator-pm8150-lN, all "pmic5-ldo"):
//
//   hsphy@88e3000  vdd      = <&pm8150_l5>   -> ldoa5   0xd6d80 uV = 880000 uV = 880 mV
//                  vdda18   = <&pm8150_l12>  -> ldoa12  0x1b7740 uV = 1800000 uV = 1800 mV
//                  vdda33   = <&pm8150_l2>   -> ldoa2   0x2ee000 uV = 3072000 uV = 3072 mV
//   ssphy@88e8000  vdd      = <&pm8150_l18>  -> ldoa18  0xc3500 uV  =  800000 uV =  800 mV
//                  core     = <&pm8150_l9>   -> ldoa9   0x124f80 uV = 1200000 uV = 1200 mV
//
// Compare with the reference board's {ldoa5 880, ldoa12 1800, ldoa2 3072, ldoa9 1200,
// ldoa18 920}: names and the first four voltages agree exactly, and the fifth differs
// because *this* board's DT asks for 800 mV on PM8150 L18 (regulator-min-microvolt =
// qcom,init-voltage = 0xc3500, regulator-max-microvolt = 0xe09c0). The reference's 920 mV
// is its own board's value, not a property of the PMIC, so it is NOT copied here.
//
// "qcom,init-mode" for all five is 0x02 = RPMH_REGULATOR_MODE_LPM -> PMIC5 LDO mode 4 for
// L2/L12/L18, 0x04 = HPM -> mode 7 for L5/L9. The console only turns them on at the DT
// voltage in HPM, which is a superset of what any one of them asks for.
//
// The VRM data command is a 3-write sequence at {address + 0x8, address + 0x0, address + 0x4}
// for {mode, voltage(mV), enable} — RPMH_REGULATOR_REG_VRM_MODE=2, _VOLTAGE=0, _ENABLE=1
// (rpmh-regulator.c: RPMH_REGULATOR_REG_VRM_* are register *indices*, and one index is one
// 4-byte RPMh data word).
#define DAGU_VRM_REG_VOLTAGE 0x0u
#define DAGU_VRM_REG_ENABLE 0x4u
#define DAGU_VRM_REG_MODE 0x8u
#define DAGU_VRM_ENABLE_ON 1u
// PMIC5 LDO modes (rpmh-regulator.c: RPMH_REGULATOR_MODE_PMIC5_LDO_{RM,LPM,HPM}).
#define DAGU_PMIC5_LDO_MODE_RM 3u
#define DAGU_PMIC5_LDO_MODE_LPM 4u
#define DAGU_PMIC5_LDO_MODE_HPM 7u

// The console votes HPM (the "active" mode) for every rail it needs: the USB PHY wants a
// regulated supply and the console runs while the rest of the SoC is idle.
#define DAGU_USB_LDO_MODE DAGU_PMIC5_LDO_MODE_HPM

// ---------------------------------------------------------------------------------------------
// PSCI. The console uses the 32-bit SMCCC function IDs directly (SMC32 calling convention).

#define DAGU_PSCI_VERSION 0x84000000ULL
#define DAGU_PSCI_SYSTEM_OFF 0x84000008ULL
#define DAGU_PSCI_SYSTEM_RESET 0x84000009ULL
#define DAGU_PSCI_FEATURES 0x8400000AULL
// SMC32 return codes worth reporting: NOT_SUPPORTED and INVALID_PARAMETERS.
#define DAGU_PSCI_NOT_SUPPORTED ((INT64)-1)
#define DAGU_PSCI_INVALID_PARAM ((INT64)-2)

// ---------------------------------------------------------------------------------------------
// Reboot-into-fastboot. Two independent stores must both be written: IMEM is what the
// bootloader's early code reads, the PMIC PON spare survives even a full power cycle so
// the secondary bootloader can confirm the reason.

// qcom,msm-imem@146bf000 -> restart_reason@65c (0x77665500 = bootloader).
// refs/dagu/Xiaomi_Kernel_OpenSource/drivers/power/reset/msm-poweroff.c writes exactly
// 0x77665500 there for "bootloader" (and 0x77665502 for "recovery").
#define DAGU_IMEM_BASE 0x146BF000ULL
#define DAGU_IMEM_SIZE 0x00001000ULL
#define DAGU_IMEM_RESTART_REASON_OFF 0x0000065Cu
#define DAGU_IMEM_REASON_BOOTLOADER 0x77665500u
#define DAGU_IMEM_REASON_RECOVERY 0x77665502u
#define DAGU_IMEM_REASON_NORMAL 0x77665501u

// spmi@c440000, PMIC arbiter v5 (qcom,ee = 0).
#define DAGU_SPMI_CORE_BASE 0x0C440000ULL
#define DAGU_SPMI_CORE_SIZE 0x00001100ULL
#define DAGU_SPMI_CHNLS_BASE 0x0C600000ULL
#define DAGU_SPMI_OBSRVR_BASE 0x0E600000ULL
#define DAGU_SPMI_CNFG_BASE 0x0C40A000ULL
#define DAGU_SPMI_CNFG_SIZE 0x00026000ULL
#define DAGU_SPMI_EE 0u
// PMIC_ARB_REG_CHNLn: PPID -> APID map inside "core" (spmi-pmic-arb.c v5).
#define DAGU_SPMI_APID_MAP_OFF 0x0900u
// SPMI_OWNERSHIP_TABLE_REG(n) = 0x700 + 4n inside "cnfg".
#define DAGU_SPMI_CNFG_OWNER_OFF 0x0700u
#define DAGU_SPMI_MAX_APIDS 512u
#define DAGU_SPMI_APID_COUNT_MASK 0x7FFu
#define DAGU_SPMI_PPID_MASK 0xFFFu
#define DAGU_SPMI_PPID_SHIFT 8u
#define DAGU_SPMI_OBS_APID_STRIDE 0x0080ULL
#define DAGU_SPMI_CHNL_APID_STRIDE 0x10000ULL
#define DAGU_SPMI_VERSION_V5_MIN 0x50000000u
#define DAGU_SPMI_VERSION_V6_MIN 0x70000000u
// One PMIC arbiter channel's command/status/data window.
#define DAGU_SPMI_CH_CMD 0x00u
#define DAGU_SPMI_CH_STATUS 0x08u
#define DAGU_SPMI_CH_RDATA0 0x18u
#define DAGU_SPMI_CH_WDATA0 0x10u
#define DAGU_SPMI_STATUS_DONE (1u << 0)
#define DAGU_SPMI_STATUS_ERR 0x0Eu
// pmic_arb_fmt_cmd_v2 is what v5 uses: (opc << 27) | ((addr & 0xff) << 4) | (bc & 7).
#define DAGU_SPMI_OP_EXT_WRITEL 0u
#define DAGU_SPMI_OP_EXT_READL 1u
#define DAGU_SPMI_CMD_OPCODE_SHIFT 27u
#define DAGU_SPMI_CMD_ADDR_SHIFT 4u
#define DAGU_SPMI_MAX_POLLS 1000u

// PM8150 PON at peripheral 0x800 -> PPID (sid << 8 | periph >> 8) = 0x008, and
// QPNP_PON_SOFT_RB_SPARE is offset 0x8F inside it. PM8150's PON is a GEN2 block
// (qpnp-power-on.c is_pon_gen2), so the reason occupies GENMASK(7, 1): reason << 1.
#define DAGU_PM8150_PON_PPID 0x008u
#define DAGU_PON_SOFT_RB_SPARE 0x8Fu
#define DAGU_PON_REASON_SHIFT 1u
#define DAGU_PON_REASON_MASK 0xFEu
// include/linux/input/qpnp-power-on.h: RECOVERY 0x01, BOOTLOADER 0x02, NORMAL 0x20.
#define DAGU_PON_REASON_NORMAL 0x20u
#define DAGU_PON_REASON_RECOVERY 0x01u
#define DAGU_PON_REASON_BOOTLOADER 0x02u

// ---------------------------------------------------------------------------------------------
// SM8250 GCC (0x00100000). Offsets verified against
// refs/dagu/Xiaomi_Kernel_OpenSource/drivers/clk/qcom/gcc-kona.c:
//   gcc_usb30_prim_master_clk          enable/halt 0xf010
//   gcc_usb30_prim_sleep_clk           enable/halt 0xf018
//   gcc_usb30_prim_mock_utmi_clk       enable/halt 0xf01c
//   gcc_usb30_prim_master_clk_src      cmd_rcgr   0xf020
//   gcc_usb30_prim_mock_utmi_clk_src   cmd_rcgr   0xf038
//   gcc_usb3_prim_phy_aux_clk          enable/halt 0xf054
//   gcc_usb3_prim_phy_com_aux_clk      enable/halt 0xf058
//   gcc_usb3_prim_phy_pipe_clk         enable/halt 0xf05c
//   gcc_usb3_prim_phy_aux_clk_src      cmd_rcgr   0xf064
//   gcc_cfg_noc_usb3_prim_axi_clk      enable/halt 0xf07c
//   gcc_aggre_usb3_prim_axi_clk        enable/halt 0xf080
//   GCC_USB30_PRIM_BCR                 0xf000
//   GCC_QUSB2PHY_PRIM_BCR              0x12000
//   GCC_USB3_PHY_PRIM_BCR              0x50000
//   GCC_USB3PHY_PHY_PRIM_BCR           0x50004
//   gpll0                              enable_reg 0x52018, MODE at the PLL base 0x0
#define DAGU_GCC_BASE 0x00100000ULL
#define DAGU_GCC_SIZE 0x001F0000ULL

#define GCC_GPLL0_MODE 0x00000u
#define GCC_GPLL0_ENABLE 0x52018u
#define GCC_USB30_PRIM_BCR 0x0F000u
#define GCC_USB30_PRIM_GDSCR 0x0F004u
#define GCC_USB30_PRIM_MASTER_CLK 0x0F010u
#define GCC_USB30_PRIM_SLEEP_CLK 0x0F018u
#define GCC_USB30_PRIM_MOCK_UTMI_CLK 0x0F01Cu
#define GCC_USB30_PRIM_MASTER_CMD_RCGR 0x0F020u
#define GCC_USB30_PRIM_MASTER_CFG_RCGR 0x0F024u
#define GCC_USB30_PRIM_MOCK_UTMI_CMD_RCGR 0x0F038u
#define GCC_USB30_PRIM_MOCK_UTMI_CFG_RCGR 0x0F03Cu
#define GCC_USB3_PRIM_PHY_AUX_CLK 0x0F054u
#define GCC_USB3_PRIM_PHY_COM_AUX_CLK 0x0F058u
#define GCC_USB3_PRIM_PHY_PIPE_CLK 0x0F05Cu
#define GCC_USB3_PRIM_PHY_AUX_CMD_RCGR 0x0F064u
#define GCC_USB3_PRIM_PHY_AUX_CFG_RCGR 0x0F068u
#define GCC_CFG_NOC_USB3_PRIM_AXI_CLK 0x0F07Cu
#define GCC_AGGRE_USB3_PRIM_AXI_CLK 0x0F080u
#define GCC_QUSB2PHY_PRIM_BCR 0x12000u
#define GCC_USB3_PHY_PRIM_BCR 0x50000u
#define GCC_USB3PHY_PHY_PRIM_BCR 0x50004u

// gdsc.c: PWR_ON_MASK = BIT(31), SW_COLLAPSE_MASK = BIT(0) on the GDSCR.
#define GCC_GDSCR_SW_COLLAPSE (1u << 0)
#define GCC_GDSCR_PWR_ON (1u << 31)
// clk-branch: the enable bit is bit 0; the halt check reports "off" in bit 31.
#define GCC_BRANCH_ENABLE_BIT (1u << 0)
#define GCC_BRANCH_CLK_OFF (1u << 31)
// gpll0 MODE: PLL_LOCK_DET is BIT(31) (clk-alpha-pll.c).
#define GCC_GPLL0_LOCK (1u << 31)

// ---------------------------------------------------------------------------------------------
// 7nm Synopsys Femto v2 HS PHY (0x088E3000). Offsets and the init sequence are taken from
// refs/dagu/Xiaomi_Kernel_OpenSource/drivers/usb/phy/phy-msm-snps-hs.c (msm_hsphy_init),
// which is this board's own driver.

#define FEMTO_USB_PHY_UTMI_CTRL0 0x3Cu    // SLEEPM BIT(0)
#define FEMTO_USB_PHY_UTMI_CTRL5 0x50u    // POR BIT(1)
#define FEMTO_HS_PHY_CTRL_COMMON0 0x54u   // RETENABLEN BIT(3), FSEL_MASK 0x7<<4
#define FEMTO_HS_PHY_CTRL_COMMON1 0x58u   // VBUSVLDEXTSEL0 BIT(4), PLLBTUNE BIT(5)
#define FEMTO_HS_PHY_CTRL_COMMON2 0x5Cu   // VREGBYPASS BIT(0)
#define FEMTO_HS_PHY_CTRL1 0x60u          // VBUSVLDEXT0 BIT(0)
#define FEMTO_HS_PHY_CTRL2 0x64u          // AUTO_RESUME BIT(0), SUSPEND_N BIT(2), _SEL BIT(3)
#define FEMTO_PARAM_OVERRIDE_X0 0x6Cu
#define FEMTO_PARAM_OVERRIDE_X1 0x70u
#define FEMTO_PARAM_OVERRIDE_X2 0x74u
#define FEMTO_PARAM_OVERRIDE_X3 0x78u
#define FEMTO_USB_PHY_CFG0 0x94u          // DATAPATH_CTRL_OVERRIDE_EN BIT(0), CMN_CTRL BIT(1)
#define FEMTO_USB_PHY_REFCLK_CTRL 0xA0u   // REFCLK_SEL_MASK 0x3, default 0x2
#define FEMTO_USB_PHY_RTUNE_SEL 0xB4u     // RTUNE_SEL BIT(0)

#define FEMTO_SLEEPM (1u << 0)
#define FEMTO_POR (1u << 1)
#define FEMTO_RETENABLEN (1u << 3)
#define FEMTO_FSEL_MASK (0x7u << 4)
#define FEMTO_VBUSVLDEXTSEL0 (1u << 4)
#define FEMTO_PLLBTUNE (1u << 5)
#define FEMTO_VREGBYPASS (1u << 0)
#define FEMTO_VBUSVLDEXT0 (1u << 0)
#define FEMTO_AUTO_RESUME (1u << 0)
#define FEMTO_SUSPEND_N (1u << 2)
#define FEMTO_SUSPEND_N_SEL (1u << 3)
#define FEMTO_UTMI_PHY_DATAPATH_CTRL_OVERRIDE_EN (1u << 0)
#define FEMTO_UTMI_PHY_CMN_CTRL_OVERRIDE_EN (1u << 1)
#define FEMTO_REFCLK_SEL_MASK 0x3u
#define FEMTO_REFCLK_SEL_DEFAULT 0x2u
#define FEMTO_RTUNE_SEL_BIT (1u << 0)

// "qcom,param-override-seq" written by *this* board's DT (qcom/dagu-sm8250.dtsi:
// &usb2_phy0), as (value, register offset) pairs. hsusb_phy_write_seq writes each value
// to its offset in order:
//   <0x67 0x6C 0xCF 0x70 0x73 0x74>
// and "qcom,global-param-override-seq" (applied when the board reports the global SKU):
//   <0xFB 0x6C 0xCF 0x70 0x73 0x74>
// The one-byte difference is X0: 0x67 for the regional SKU, 0xFB for the global one.
#define DAGU_HSLPHY_PARAM_OVRD_X0 0x67u
#define DAGU_HSLPHY_PARAM_OVRD_X0_GLOBAL 0xFBu
#define DAGU_HSLPHY_PARAM_OVRD_X1 0xCFu
#define DAGU_HSLPHY_PARAM_OVRD_X2 0x73u
#define DAGU_HSLPHY_PARAM_OVRD_X3 0x73u

// ---------------------------------------------------------------------------------------------
// QSCRATCH wrapper inside USB0 core_base (dwc3-msm.c): QSCRATCH_REG_OFFSET 0xF8800.

#define QSCRATCH_REG_OFFSET 0x000F8800u
#define QSCRATCH_GENERAL_CFG (QSCRATCH_REG_OFFSET + 0x08u)
#define QSCRATCH_HS_PHY_CTRL (QSCRATCH_REG_OFFSET + 0x10u)
#define QSCRATCH_CGCTL (QSCRATCH_REG_OFFSET + 0x28u)
#define QSCRATCH_SS_PHY_CTRL (QSCRATCH_REG_OFFSET + 0x30u)
#define QSCRATCH_PWR_EVNT_IRQ_STAT (QSCRATCH_REG_OFFSET + 0x58u)
#define QSCRATCH_PIPE_UTMI_CLK_SEL (1u << 0)
#define QSCRATCH_PIPE3_PHYSTATUS_SW (1u << 3)
#define QSCRATCH_PIPE_UTMI_CLK_DIS (1u << 8)
#define QSCRATCH_UTMI_OTG_VBUS_VALID (1u << 20)
#define QSCRATCH_SW_SESSVLD_SEL (1u << 28)
#define QSCRATCH_LANE0_PWR_PRESENT (1u << 24)

// ---------------------------------------------------------------------------------------------
// Synopsys DWC3 register file (offsets inside USB0 core_base, dwc3/core.h).

#define DWC3_GSBUSCFG0 0xC100u
#define DWC3_GSBUSCFG1 0xC104u
#define DWC3_GCTL 0xC110u
#define DWC3_GSNPSID 0xC120u
#define DWC3_GUSB2PHYCFG(n) (0xC200u + ((n) * 0x04u))
#define DWC3_GUSB3PIPECTL(n) (0xC2C0u + ((n) * 0x04u))
#define DWC3_GTXFIFOSIZ(n) (0xC300u + ((n) * 0x04u))
#define DWC3_GEVNTADRLO(n) (0xC400u + ((n) * 0x10u))
#define DWC3_GEVNTADRHI(n) (0xC404u + ((n) * 0x10u))
#define DWC3_GEVNTSIZ(n) (0xC408u + ((n) * 0x10u))
#define DWC3_GEVNTCOUNT(n) (0xC40Cu + ((n) * 0x10u))
// Event-buffer size register: INTMASK is bit 31 and the ring length is the low 16 bits
// (dwc3 core.h:337-338). dwc3_event_buffers_cleanup() (core.c:415-427) detaches the ring by
// writing INTMASK | SIZE(0) after the address registers are cleared; the device manager needs
// exactly that before the event-ring memory can be handed to another owner.
#define DWC3_GEVNTSIZ_INTMASK (1u << 31)
#define DWC3_GEVNTSIZ_SIZE(n) ((n) & 0xFFFFu)

#define DWC3_DCFG 0xC700u
#define DWC3_DCTL 0xC704u
#define DWC3_DEVTEN 0xC708u
#define DWC3_DSTS 0xC70Cu
#define DWC3_DALEPENA 0xC720u
#define DWC3_DEPCMDPAR2(n) (0xC800u + ((n) * 0x10u))
#define DWC3_DEPCMDPAR1(n) (0xC804u + ((n) * 0x10u))
#define DWC3_DEPCMDPAR0(n) (0xC808u + ((n) * 0x10u))
#define DWC3_DEPCMD(n) (0xC80Cu + ((n) * 0x10u))

#define DWC3_GCTL_PRTCAPDIR(n) ((n) << 12)
#define DWC3_GCTL_PRTCAP_DEVICE 2u

// GUSB2PHYCFG bits (core.h: DWC3_GUSB2PHYCFG_SUSPHY = BIT(6), ENBLSLPM = BIT(8)).
#define DWC3_GUSB2PHYCFG_SUSPHY (1u << 6)
#define DWC3_GUSB2PHYCFG_ENBLSLPM (1u << 8)

// DCFG: speed in bits 2:0, device address in bits 9:3 (core.h DWC3_DCFG_DEVADDR).
#define DWC3_DCFG_HIGHSPEED 0u
#define DWC3_DCFG_SPEED_MASK 0x7u
#define DWC3_DCFG_DEVADDR(n) (((n) & 0x7Fu) << 3)
#define DWC3_DCFG_DEVADDR_MASK (0x7Fu << 3)

// DCTL: RUN_STOP BIT(31), CSFTRST BIT(30) (core.h).
#define DWC3_DCTL_CSFTRST (1u << 30)
#define DWC3_DCTL_RUN_STOP (1u << 31)

#define DWC3_DSTS_CONNECTSPD_MASK 0x7u
// DSTS.DEVCTRLHLT (core.h:485): the device controller reports here that it really halted after
// RUN_STOP was cleared; dwc3_gadget_run_stop() polls it before declaring the stop complete.
#define DWC3_DSTS_DEVCTRLHLT (1u << 22)

// GSNPSID is the Synopsys core id; its top half identifies the USB3/USB31 IP.
#define DWC3_GSNPSID_MASK 0xFFFF0000u
#define DWC3_GSNPSID_USB3 0x55330000u
#define DWC3_GSNPSID_USB31 0x55340000u
#define DWC3_GSNPSID_USB31_3331 0x33310000u

// Device commands (dwc3: DWC3_DEPCMD_*).
#define DWC3_DEPCMD_SETEPCONFIG 0x01u
#define DWC3_DEPCMD_SETTRANSFRESOURCE 0x02u
#define DWC3_DEPCMD_SETSTALL 0x04u
#define DWC3_DEPCMD_CLEARSTALL 0x05u
#define DWC3_DEPCMD_STARTTRANSFER 0x06u
#define DWC3_DEPCMD_ENDTRANSFER 0x08u
#define DWC3_DEPCMD_DEPSTARTCFG 0x09u
#define DWC3_DEPCMD_CMDIOC (1u << 8)
#define DWC3_DEPCMD_CMDACT (1u << 10)
#define DWC3_DEPCMD_HIPRI_FORCERM (1u << 11)
#define DWC3_DEPCMD_STATUS(x) (((x) >> 12) & 0x0Fu)
#define DWC3_DEPCMD_PARAM(x) (((x) & 0x7Fu) << 16)
#define DWC3_DEPCMD_RSC_IDX(x) (((x) >> 16) & 0x7Fu)

#define DWC3_DALEPENA_EP(n) (1u << (n))

// DEPCFG fields.
#define DWC3_DEPCFG_EP_TYPE(n) (((n) & 0x3u) << 1)
#define DWC3_DEPCFG_MAX_PACKET_SIZE(n) (((n) & 0x7FFu) << 3)
#define DWC3_DEPCFG_FIFO_NUMBER(n) (((n) & 0x1Fu) << 17)
#define DWC3_DEPCFG_XFER_COMPLETE_EN (1u << 8)
#define DWC3_DEPCFG_XFER_IN_PROGRESS_EN (1u << 9)
#define DWC3_DEPCFG_XFER_NOT_READY_EN (1u << 10)
#define DWC3_DEPCFG_EP_NUMBER(n) (((n) & 0x1Fu) << 25)
#define DWC3_DEPXFERCFG_NUM_XFER_RES(n) ((n) & 0xFFFFu)

// TRB control word.
#define DWC3_TRB_CTRL_HWO (1u << 0)
#define DWC3_TRB_CTRL_LST (1u << 1)
#define DWC3_TRB_CTRL_CHN (1u << 2)
#define DWC3_TRB_CTRL_CSP (1u << 3)
#define DWC3_TRB_CTRL_TRBCTL(n) (((n) & 0x3Fu) << 4)
#define DWC3_TRB_CTRL_ISP_IMI (1u << 10)
#define DWC3_TRB_CTRL_IOC (1u << 11)
#define DWC3_TRB_SIZE_MASK 0x00FFFFFFu
#define DWC3_TRB_SIZE_TRBSTS(x) (((x) >> 28) & 0x0Fu)
#define DWC3_TRBSTS_SETUP_PENDING 2u

#define DWC3_TRBCTL_NORMAL DWC3_TRB_CTRL_TRBCTL(1)
#define DWC3_TRBCTL_CONTROL_SETUP DWC3_TRB_CTRL_TRBCTL(2)
#define DWC3_TRBCTL_CONTROL_STATUS2 DWC3_TRB_CTRL_TRBCTL(3)
#define DWC3_TRBCTL_CONTROL_STATUS3 DWC3_TRB_CTRL_TRBCTL(4)
#define DWC3_TRBCTL_CONTROL_DATA DWC3_TRB_CTRL_TRBCTL(5)

// Event kinds.
#define DWC3_DEPEVT_XFERCOMPLETE 1u
#define DWC3_DEPEVT_XFERNOTREADY 3u
#define DEPEVT_STATUS_CONTROL_STATUS 2u

#define DWC3_DEV_EVENT_DISCONNECT 0u
#define DWC3_DEV_EVENT_RESET 1u
#define DWC3_DEV_EVENT_CONNECT_DONE 2u

// ---------------------------------------------------------------------------------------------
// Vendor interface (interface 2 of the Apple identity): the DMA carve-out its bulk pair uses.
//
// These are offsets inside the console's one physically-contiguous 64 KiB block, which is defined
// and documented in DaguUsbCdc.h (DAGU_USB_DMA_TOTAL) -- they are named here rather than written as
// literals at the use site, so the allocation table lives next to the register map it feeds. The
// block's high half is free in practice: the EP1 IN staging area starts at 0x4000 but is only ever
// filled DAGU_USB_TX_CHUNK (16 KiB, so up to 0x7FFF) at a time, which leaves 0x8000..0xFFFF to carve.
//
//   0xA000..0xA03F  EP3 OUT (dep6) TRB, 64 B aligned, one NORMAL TRB
//   0xA100..0xA8FF  EP3 OUT RX buffer (2 KiB)
//   0xB000..0xB03F  EP4 IN  (dep7) TRB, 64 B aligned, room for a data + ZLP chain (2 x 16 B)
//   0xB100..0xB8FF  EP4 IN  TX staging (2 KiB)
//
// Alignment matters: every TRB carries a 64-bit physical buffer address and each cache line the
// driver cleans or invalidates is 64 bytes, so both the TRB arrays and the buffers are 64 B aligned.
#define DAGU_USB_DMA_VOUT_TRB_OFF 0xA000u
#define DAGU_USB_DMA_VOUT_BUF_OFF 0xA100u
#define DAGU_USB_DMA_VOUT_BUF_BYTES 0x0800u
#define DAGU_USB_DMA_VIN_TRB_OFF 0xB000u
#define DAGU_USB_DMA_VIN_BUF_OFF 0xB100u
#define DAGU_USB_DMA_VIN_BUF_BYTES 0x0800u

#endif  // DAGU_USB_HW_H

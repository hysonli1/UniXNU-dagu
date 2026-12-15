// SPDX-License-Identifier: BSD-2-Clause-Patent
// dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC) PCIe0 + QCA6390 board constants.
//
// This header is the single source of the *numbers* the M5 Wi-Fi stop-loss probe needs, and
// nothing else: no MMIO, no IOKit, no state. Every value below was re-derived for this board
// from `.cache/device-dump-20261201/fdt.dts` unless the comment says otherwise, because the
// same SoC appears in two other trees with different pin numbers (the J716F tablet puts its
// Bluetooth UART on SE6/GPIO16-19; dagu uses SE5/GPIO12-15 and must not inherit those rows).
//
// Provenance, node by node (dagu fdt.dts):
//
//   pcie0:   qcom,pcie@1c00000            reg/reg-names, ranges    (fdt.dts:10797-10853)
//   gdsc:    qcom,gdsc@16b004             pcie_0_gdsc              (fdt.dts:3805-3811)
//   wlan:    qcom,cnss-qca6390@b0000000   wlan-en-gpio             (fdt.dts:8120-8157)
//   pins:    pcie0_perst_default / pcie0_clkreq_default / pcie0_wake_default / cnss_pins
//   clocks:  qcom,gcc@100000 (reg 0x100000+0x1f0000) + clock-names of the pcie0 node; the
//            branch register offsets and their hardware-gated bits are gcc-kona.c's PCIe0 rows
//            (clk/qcom/gcc-kona.c:2229-2316, 2503-2520, 1567-1580, 1861-1875).
//   phy:     qcom,phy-sequence (99 triplets), qcom,phy-status-offset 0x814 / bit 6,
//            qcom,phy-power-down-offset 0x840, qcom,pcie-phy-ver 0x44e.
//
// Two independent transcriptions of the 99-step sequence were compared before this table was
// written: this board's live FDT and the TB-J716F (same SM8250-AC silicon, same QCA6390) tree
// that already trained this exact PHY to L0 on hardware. They agree byte for byte.
//
// What is deliberately *not* here: SMMU stream tables, the BDF->SID hash table, MHI/BHI, BARs
// and any DMA window. Phase A stops at "the endpoint answers its config space"; everything that
// could make the bus unhappy afterwards belongs to a later phase with its own rollback story.
#ifndef DAGU_WIFI_BOARD_H
#define DAGU_WIFI_BOARD_H

#include "types.h"
// The GCC, TLMM, and Stage-1 SMMU LPAE format facts themselves live in package/_Qcom now;
// everything below is this board's own choice OF those facts (which pins, which branches, in which
// order, which stream), never a second copy of an offset or descriptor layout. KonaClkTable.h also
// carries the authority table the host suite cross-checks.
#include "../_Qcom/clk/KonaClkTable.h"
#include "../_Qcom/pinctrl/QcomTlmm.h"
#include "../_Qcom/smmu/IoSmmuPgtable.h"

// ---------------------------------------------------------------------------------------------
// PCIe0 MMIO windows (dagu fdt.dts pcie0 reg/reg-names, in the same order as the DT).
//
//   parf   0x01C00000  0x3000     PARF (controller glue registers)
//   phy    0x01C06000  0x1000     QMP Gen3x1 SerDes
//   dm_core 0x60000000 0xf1d      DBI (DesignWare core registers, the RC's own config space)
//   elbi   0x60000F20  0xa8       ELBI (link training trigger on some SoCs; unused by Phase A)
//   iatu   0x60001000  0x1000     iATU outbound windows
//   conf   0x60100000  0x100000   RC config window (what the iATU maps onto bus 1)
//   MEM    0x60300000  0x3D00000  prefetchable memory window (ranges "0x2000000")
//
// PARF is 0x3000 because the DT says so; only the low 0x1000 is touched (highest Phase A offset
// is PARF_DEVICE_TYPE at 0x1000, then the BDF->SID table at 0x2000 which Phase A leaves alone).
#define DAGU_WIFI_PARF_BASE          0x01C00000ULL
#define DAGU_WIFI_PARF_SIZE          ((UINT32)0x3000u)
#define DAGU_WIFI_PHY_BASE           0x01C06000ULL
#define DAGU_WIFI_PHY_SIZE           ((UINT32)0x1000u)
#define DAGU_WIFI_DBI_BASE           0x60000000ULL
#define DAGU_WIFI_DBI_SIZE           ((UINT32)0x1000u)
#define DAGU_WIFI_ELBI_BASE          0x60000F20ULL
#define DAGU_WIFI_ELBI_SIZE          ((UINT32)0x00A8u)
#define DAGU_WIFI_ATU_BASE           0x60001000ULL
#define DAGU_WIFI_ATU_SIZE           ((UINT32)0x1000u)
#define DAGU_WIFI_CFG_BASE           0x60100000ULL
#define DAGU_WIFI_CFG_SIZE           ((UINT32)0x00100000u)
#define DAGU_WIFI_MEM_BASE           0x60300000ULL
#define DAGU_WIFI_MEM_SIZE           ((UINT32)0x03D00000u)

// Root-complex topology Phase A programs: bus 0 = the RC itself, bus 1 = the QCA6390, which is
// dev 0 / fn 0 on bus 1 because the module is the only thing behind PCIe0.
#define DAGU_WIFI_RC_PRIMARY_BUS     0u
#define DAGU_WIFI_EP_BUS             1u
#define DAGU_WIFI_EP_DEV             0u
#define DAGU_WIFI_EP_FN              0u
// DBI bus-numbers register value (PCI_PRIMARY_BUS): primary 0, secondary 1, subordinate 1.
#define DAGU_WIFI_DBI_BUS_NUMBERS_RC_VALUE 0x00010100u

// ---------------------------------------------------------------------------------------------
// GCC: global clock controller. The window is the DT's own reg length (qcom,gcc@100000 reg
// <0x100000 0x1f0000>, fdt.dts:3699-3710), i.e. it runs to 0x2EFFFF, because two of the ten
// branches Phase A waits for live above 0x90000 (pcie_tbu_clk 0x9000C, ddrss_pcie_sf_tbu_clk
// 0x8D058). QCOM_GCC_WINDOW_BYTES is that number; the QUP-only 0x60000 subrange
// (QCOM_GCC_QUP_WINDOW_BYTES) would not even reach pcie_tbu.
#define DAGU_WIFI_GCC_BASE           QCOM_GCC_BASE
#define DAGU_WIFI_GCC_SIZE           QCOM_GCC_WINDOW_BYTES

// APCS votes (gcc-kona.c enable_reg of every branch below).
#define DAGU_WIFI_GCC_GPLL0_STATUS            QCOM_GCC_GPLL0_STATUS  // bit 31 = PLL lock detect
#define DAGU_WIFI_GCC_GPLL_LOCK_DET           QCOM_GCC_GPLL_LOCK_DET
#define DAGU_WIFI_GCC_APCS_GPLL_ENA_VOTE      QCOM_GCC_APCS_GPLL_ENA_VOTE  // bit 0 = GPLL0
#define DAGU_WIFI_GCC_GPLL0_VOTE              QCOM_GCC_GPLL0_VOTE
#define DAGU_WIFI_GCC_APCS_CLOCK_BRANCH_ENA_VOTE QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE

// The six PCIe0 branches voted through 0x52008 (gcc-kona.c enable_mask of each clk_branch):
// bit0 slv_axi, bit1 mstr_axi, bit2 cfg_ahb, bit3 aux, bit4 pipe, bit5 slv_q2a.
#define DAGU_WIFI_GCC_PCIE0_VOTE_MASK         QCOM_GCC_VOTE_PCIE0_ALL

// pcie_0_gdsc. The DT gives it its own node at 0x0016B004; gdsc.c drives that same word through
// the GCC regmap, so absolute address == GCC + 0x6B004. Power on = clear SW_COLLAPSE, wait PWR_ON.
// (gdsc.c:26,32 are the two bit positions; the DT node is fdt.dts:3805-3811.)
#define DAGU_WIFI_GDSC_BASE           (QCOM_GCC_BASE + (UINT64)QCOM_GCC_GDSCR_PCIE_0)
#define DAGU_WIFI_GDSC_GCC_OFFSET     QCOM_GCC_GDSCR_PCIE_0
#define DAGU_WIFI_GDSC_SW_COLLAPSE    QCOM_GDSC_SW_COLLAPSE
#define DAGU_WIFI_GDSC_PWR_ON         QCOM_GDSC_PWR_ON

// PCIe0 PHY's own resets (gcc-kona.c reset_map: GCC_PCIE_0_BCR 0x6b000, GCC_PCIE_0_PHY_BCR
// 0x6c01c). Assert = bit 0 set, deassert = bit 0 clear; the vendor driver pulses each one.
#define DAGU_WIFI_GCC_PCIE0_BCR       QCOM_GCC_BCR_PCIE_0
#define DAGU_WIFI_GCC_PCIE0_PHY_BCR   QCOM_GCC_BCR_PCIE_0_PHY
#define DAGU_WIFI_GCC_BCR_ASSERT      QCOM_GCC_BCR_ASSERT

// pcie_0_aux_clk_src: 19.2 MHz from the always-on crystal (src 0, div 1, M=N=D=0).
#define DAGU_WIFI_GCC_PCIE0_AUX_CMD_RCGR  QCOM_GCC_PCIE_0_AUX_CMD_RCGR
#define DAGU_WIFI_GCC_PCIE0_AUX_CFG_RCGR  QCOM_GCC_PCIE_0_AUX_CFG_RCGR
#define DAGU_WIFI_GCC_AUX_CFG_SRC_XO      QCOM_GCC_PCIE_0_AUX_CFG_XO
#define DAGU_WIFI_GCC_RCG_CMD_ROOT_EN     QCOM_GCC_RCG_CMD_ROOT_EN

// pcie_phy_refgen_clk_src: GPLL0_OUT_MAIN (1200 MHz) / (hid 11 + 1) = 100 MHz.
#define DAGU_WIFI_GCC_PCIE_PHY_REFGEN_CMD QCOM_GCC_PCIE_PHY_REFGEN_CMD
#define DAGU_WIFI_GCC_PCIE_PHY_REFGEN_CFG QCOM_GCC_PCIE_PHY_REFGEN_CFG
#define DAGU_WIFI_GCC_REFGEN_CFG_VALUE    QCOM_GCC_PCIE_PHY_REFGEN_CFG_VALUE  // src_sel 1 | hid 11

// The ten branches Phase A waits for, in the order the probe reports them as a bit mask. The rows
// are KonaClkTable.h's kQcomClkPcie0Branches -- one table, aliased here, not a transcription:
// every offset, the register that gates each branch and the two hardware-gated flags are
// gcc-kona.c's halt_reg/enable_reg/hwcg_bit rows, checked by package/_Qcom/clk's own suite.
#define DAGU_WIFI_CBCR_COUNT          QCOM_CLK_BRANCH_COUNT
#define DAGU_WIFI_CBCR_OFF           QCOM_CBCR_CLK_OFF   // CLK_OFF: branch is not clocked
#define DAGU_WIFI_CBCR_HWCG          QCOM_CBCR_HWCG_ACK  // hw gate ack (slv_axi, cfg_ahb)
// Bits 0..4 are the branches the controller itself cannot be reached without: slv_axi,
// mstr_axi, cfg_ahb, aux, slv_q2a. A probe that finds any of them off must stop before PARF.
#define DAGU_WIFI_CBCR_REQUIRED_MASK  ((UINT32)0x0000001Fu)

typedef QcomClkBranchRow DaguWifiClockBranch;
#define kDaguWifiClockBranches kQcomClkPcie0Branches

// The five directly-enabled branches again as named offsets, so the power sequence below reads as
// register names instead of table indices. The test asserts each one equals its row above.
#define DAGU_WIFI_GCC_PCIE_PHY_AUX_CBCR     QCOM_GCC_PCIE_PHY_AUX_CBCR
#define DAGU_WIFI_GCC_PCIE0_REFGEN_CBCR     QCOM_GCC_PCIE_0_REFGEN_CBCR
#define DAGU_WIFI_GCC_PCIE_WIFI_CLKREF_EN   QCOM_GCC_PCIE_WIFI_CLKREF_EN
#define DAGU_WIFI_GCC_PCIE_TBU_CBCR         QCOM_GCC_AGGRE_NOC_PCIE_TBU_CBCR
#define DAGU_WIFI_GCC_DDRSS_PCIE_SF_TBU_CBCR QCOM_GCC_DDRSS_PCIE_SF_TBU_CBCR

// ---------------------------------------------------------------------------------------------
// TLMM (pin controller): one 16 MiB window, three offset tiles. dagu fdt.dts pinctrl@f000000
// reg <0xf000000 0x1000000>; pinctrl-kona.c NORTH = 0x00900000. GPIO 20, 79, 80 and 81 are all
// NORTH rows there ([20] PINGROUP(20, NORTH, qup7...), [79]/[80] PINGROUP(..., NORTH, pci_e0...),
// [81] PINGROUP(..., NORTH, phase_flag14...)), i.e. 0x0F900000 + gpio*0x1000:
//
//   gpio20 0x0F914000  WLAN_EN      output, pull-up, 16 mA (dts: drive-strength 0x10)
//   gpio79 0x0F94F000  PCIE0_PERST# output, pull-down,  2 mA (dts: pcie0_perst_default)
//   gpio80 0x0F950000  PCIE0_CLKREQ func 1 (pci_e0), pull-up, 2 mA (dts: pcie0_clkreq_default)
//   gpio81 0x0F951000  PCIE0_WAKE#  input,  pull-up, 2 mA (dts: pcie0_wake_default)
//
// The ctl words are pinctrl-kona.c's own field layout (pull 1:0, mux 5:2, drive 8:6 = mA/2-1,
// OE 9, from PINGROUP's mux_bit/pull_bit/drv_bit/oe_bit) applied to the dts values above.
// Every one of these is QcomTlmm's number, aliased. The ONE thing that stays local is
// DAGU_WIFI_TLMM_NORTH_SIZE: how much of the tile Phase A asks its own HAL to map (1 MiB is
// cheaper to hold uncached than the controller's 16 MiB, and every pin this probe touches is in
// NORTH). QcomTlmm itself maps one 4 KiB page per pad, so it needs no tile size at all.
#define DAGU_WIFI_TLMM_BASE           QCOM_TLMM_BASE
#define DAGU_WIFI_TLMM_NORTH_SIZE     ((UINT32)0x00100000u)
#define DAGU_WIFI_TLMM_NORTH          QCOM_TLMM_NORTH
#define DAGU_WIFI_TLMM_GPIO_STRIDE    QCOM_TLMM_STRIDE
#define DAGU_WIFI_TLMM_REG_CTL        QCOM_TLMM_CTL  // ctl word
#define DAGU_WIFI_TLMM_REG_IO         QCOM_TLMM_IO   // bit0 in, bit1 out

#define DAGU_WIFI_TLMM_DRIVE_2MA      QCOM_TLMM_DRV_2MA   // mA/2 - 1
#define DAGU_WIFI_TLMM_DRIVE_16MA     QCOM_TLMM_DRV_16MA

#define DAGU_WIFI_GPIO_WLAN_EN        20u
#define DAGU_WIFI_GPIO_PCIE0_PERST    79u
#define DAGU_WIFI_GPIO_PCIE0_CLKREQ   80u
#define DAGU_WIFI_GPIO_PCIE0_WAKE     81u

#define DAGU_WIFI_PIN_COUNT           4u
#define DAGU_WIFI_PIN_LEVEL_LOW       0u
#define DAGU_WIFI_PIN_LEVEL_HIGH      1u
#define DAGU_WIFI_PIN_LEVEL_INPUT     (-1)

typedef struct DaguWifiPinPlan {
    const CHAR8 *name;
    UINT32       gpio;        // TLMM pin number within the tile
    UINT32       ctl;         // ctl word written to the pin
    INT32        level;       // level driven at probe time, or DAGU_WIFI_PIN_LEVEL_INPUT
} DaguWifiPinPlan;

// Order matters: PERST# is held low and CLKREQ#/WAKE# are muxed before WLAN_EN is even driven,
// which is the order the vendor driver and the already-working QCA6390 tree use.
//
// The ctl words are *encoded*, not transcribed: qcomTlmmEncodeCtl is constexpr in C++, so this
// table is still a constant initialiser (no static constructor) while the field layout has exactly
// one source. The comments carry the resulting value, and package/Wifi/tests asserts both the
// number and the encoder's agreement.
static const DaguWifiPinPlan kDaguWifiPins[DAGU_WIFI_PIN_COUNT] = {
    // pull-down(1) | func 0 | 2 mA | OE                 = 0x201
    {"pcie0_perst", DAGU_WIFI_GPIO_PCIE0_PERST,
     qcomTlmmEncodeCtl(0u, QCOM_TLMM_PULL_DOWN, QCOM_TLMM_DRV_2MA, true), DAGU_WIFI_PIN_LEVEL_LOW},
    // pull-up(3)   | func 1 (pci_e0) | 2 mA, input       = 0x007
    {"pcie0_clkreq", DAGU_WIFI_GPIO_PCIE0_CLKREQ,
     qcomTlmmEncodeCtl(1u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, false),
     DAGU_WIFI_PIN_LEVEL_INPUT},
    // pull-up(3)   | func 0 | 2 mA, input                = 0x003
    {"pcie0_wake", DAGU_WIFI_GPIO_PCIE0_WAKE,
     qcomTlmmEncodeCtl(0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA, false),
     DAGU_WIFI_PIN_LEVEL_INPUT},
    // pull-up(3)   | func 0 | 16 mA | OE                 = 0x3C3, starts low
    {"wlan_en", DAGU_WIFI_GPIO_WLAN_EN,
     qcomTlmmEncodeCtl(0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_16MA, true), DAGU_WIFI_PIN_LEVEL_LOW},
};

// ---------------------------------------------------------------------------------------------
// PARF registers (pcie-qcom.c PCIE20_PARF_*; the "_V2" rows are the 64-bit split registers the
// newer cores use instead of the packed 32-bit ones).
#define DAGU_WIFI_PARF_SYS_CTRL            ((UINT32)0x0000u)
#define DAGU_WIFI_PARF_PM_CTRL             ((UINT32)0x0020u)
#define DAGU_WIFI_PARF_PHY_CTRL            ((UINT32)0x0040u)
#define DAGU_WIFI_PARF_MHI_CLOCK_RESET_CTRL ((UINT32)0x0174u)
#define DAGU_WIFI_PARF_AXI_MSTR_WR_ADDR_HALT2 ((UINT32)0x01A8u)
#define DAGU_WIFI_PARF_LTSSM               ((UINT32)0x01B0u)
// The controller's own error evidence, read only on a failure path (DaguWifiPhaseC.cpp, F6). Both are
// read-only latches that answer *below* the aperture, so they survive a dead endpoint and still say
// whether the RC saw an abort/UR on the link or a core-level fault (pcie-qcom.c PARF register names).
#define DAGU_WIFI_PARF_INT_ALL_STATUS      ((UINT32)0x0224u)
#define DAGU_WIFI_PARF_CORE_ERRORS         ((UINT32)0x03C0u)
#define DAGU_WIFI_PARF_DBI_BASE_V2         ((UINT32)0x0350u)
#define DAGU_WIFI_PARF_DBI_BASE_V2_HI      ((UINT32)0x0354u)
#define DAGU_WIFI_PARF_SLV_SPACE_V2        ((UINT32)0x0358u)
#define DAGU_WIFI_PARF_SLV_SPACE_V2_HI     ((UINT32)0x035Cu)
#define DAGU_WIFI_PARF_ATU_BASE            ((UINT32)0x0634u)
#define DAGU_WIFI_PARF_ATU_BASE_HI         ((UINT32)0x0638u)
#define DAGU_WIFI_PARF_DEVICE_TYPE         ((UINT32)0x1000u)
// Phase B material, listed so nobody has to guess the offsets later; Phase A never writes them.
//
// BDF_TO_SID_TABLE is 256 words at PARF+0x2000, indexed by crc8(bdf_be16) (pci-msm.c:75, :4861).
// Nothing in the hardware clears it at power-on and Linux' own driver therefore zeroes the whole
// thing before programming a single entry (pci-msm.c:4860-4861); the SM8250 QCA6390 reference does
// the same (J716fWcnProbe.cpp:1413-1418), and *then* clears bit 0 of CFG before writing the entry.
#define DAGU_WIFI_PARF_BDF_TO_SID_TABLE    ((UINT32)0x2000u)
#define DAGU_WIFI_PARF_BDF_TO_SID_CFG      ((UINT32)0x2C00u)
#define DAGU_WIFI_PARF_BDF_TO_SID_SLOTS    ((UINT32)256u)
// CFG bit 0 is the one bit the reference implementation clears before relying on the table. Its
// public name is unknown (no downstream driver spells it out), so it is named by what clearing it
// does in the reference, not by a guessed function.
#define DAGU_WIFI_PARF_BDF_TO_SID_CFG_BYPASS BIT(0)

#define DAGU_WIFI_PARF_DEVICE_TYPE_RC      ((UINT32)0x00000004u)
// PHY_CTRL bit 0 is the QMP's soft reset; the vendor init clears it before touching the PHY.
#define DAGU_WIFI_PARF_PHY_CTRL_RESET      BIT(0)
// Bits the vendor cfg_1_9_0 init clears/sets in this exact order. The vendor driver does not
// name any of them, so they are named here by what the write does, not by a guessed function.
#define DAGU_WIFI_PARF_SYS_CTRL_BIT29      BIT(29)
#define DAGU_WIFI_PARF_PM_CTRL_BIT5        BIT(5)
#define DAGU_WIFI_PARF_MHI_CLOCK_RESET_BIT4 BIT(4)
#define DAGU_WIFI_PARF_AXI_HALT2_EN        BIT(31)
#define DAGU_WIFI_PARF_SLV_SPACE_V2_HI_VAL ((UINT32)0x80000000u)
#define DAGU_WIFI_PARF_LTSSM_ENABLE        BIT(8)

// ---------------------------------------------------------------------------------------------
// DBI (DesignWare core) registers. The RC's config space starts at 0x000, the PCIe extended
// capability block at 0x70, and the Synopsys debug registers near the end of the 0xf1d window.
#define DAGU_WIFI_DBI_VENDOR_DEVICE        ((UINT32)0x0000u)  // vendor id [15:0], device id [31:16]
#define DAGU_WIFI_DBI_COMMAND              ((UINT32)0x0004u)
#define DAGU_WIFI_DBI_CLASS_REVISION       ((UINT32)0x0008u)
#define DAGU_WIFI_DBI_BUS_NUMBERS          ((UINT32)0x0018u)
#define DAGU_WIFI_DBI_MEM_BASE_LIMIT       ((UINT32)0x0020u)
#define DAGU_WIFI_DBI_LINK_CAPABILITIES    ((UINT32)0x007Cu)
#define DAGU_WIFI_DBI_LINK_CTRL_STATUS     ((UINT32)0x0080u)
#define DAGU_WIFI_DBI_PORT_DEBUG0          ((UINT32)0x0728u)
#define DAGU_WIFI_DBI_PORT_DEBUG1          ((UINT32)0x072Cu)

#define DAGU_WIFI_DBI_COMMAND_MEM_SPACE    BIT(1)
#define DAGU_WIFI_DBI_COMMAND_BUS_MASTER   BIT(2)
#define DAGU_WIFI_DBI_COMMAND_RC_VALUE     (DAGU_WIFI_DBI_COMMAND_MEM_SPACE | DAGU_WIFI_DBI_COMMAND_BUS_MASTER)
// Why this value has to be written *twice* in a boot: Phase A programs it once, but the QCA6390's own
// C1-0 step 8 pulses PCIE_SOC_GLOBAL_RESET, which is a chip-internal PCIe core reset -- and that clears
// the root port's command register (and its bus numbers and forwarding window) back to 0. The vendor
// driver records the same behaviour for a link-down reset:
//   pci-msm.c:5169-5170  /* restore BME that gets cleared after link_down reset */
// Phase A therefore arms it only once the link is up (a command register written before the link is
// training nothing), and Phase C re-programs it after C1-0 (DaguWifiPhaseC.cpp restoreRootPort()).
// With MEM_SPACE clear the RC drops memory TLPs entirely: the symptom is an AMSS boot that stalls with
// a UR at the endpoint, not a link fault.
// PORT_DEBUG1 bit 4 is the Synopsys "smlh_link_up" output; PORT_DEBUG0[5:0] is the LTSSM state.
#define DAGU_WIFI_DBI_PORT_DEBUG1_LINK_UP  BIT(4)
#define DAGU_WIFI_DBI_PORT_DEBUG0_LTSSM_MASK ((UINT32)0x0000003Fu)

// PCIe capability: Link Status lives at 0x82, i.e. the high half of the 32-bit read at 0x80
// (Link Control is the low half). Speed is status[3:0], negotiated width is status[9:4] and is
// encoded as the lane count itself (1, 2, 4, 8, 16, 32), not as a log2 index.
#define DAGU_WIFI_PCIE_LINK_STATUS_SPEED_MASK ((UINT32)0x0000000Fu)
#define DAGU_WIFI_PCIE_LINK_STATUS_WIDTH_MASK ((UINT32)0x000003F0u)
#define DAGU_WIFI_PCIE_LINK_STATUS_WIDTH_SHIFT 4u

// ---------------------------------------------------------------------------------------------
// QCA6390 identity. The endpoint answers vendor 0x17CB (Qualcomm) and device 0x1101 ("Hastings",
// the QCA6390 Wi-Fi function); a 32-bit little-endian read of config dword 0 therefore returns
// 0x110117CB. That word is the whole pass/fail criterion of Phase A.
#define DAGU_WIFI_QCA_VENDOR_ID       ((UINT16)0x17CBu)
#define DAGU_WIFI_QCA_DEVICE_ID       ((UINT16)0x1101u)
#define DAGU_WIFI_QCA_VENDOR_DEVICE   ((UINT32)0x110117CBu)
#define DAGU_WIFI_CFG_VENDOR_DEVICE   ((UINT32)0x0000u)  // config-space dword 0
#define DAGU_WIFI_CFG_CLASS_REVISION  ((UINT32)0x0008u)  // dword 2: class [31:8], revision [7:0]
#define DAGU_WIFI_CFG_SUBSYSTEM_IDS   ((UINT32)0x002Cu)  // dword 11: subsys device [15:0], vendor [31:16]

// ---------------------------------------------------------------------------------------------
// QMP Gen3x1 PHY.
//
// The status register is the DT's qcom,phy-status-offset 0x814; its bit 6 is the PHY's "still
// busy" output, so "ready" is *that bit clear*, polled by the vendor driver (pci-msm.c:3706).
// The power-down offset (qcom,phy-power-down-offset 0x840) is part of the 99-step table itself
// (step 0), so the table needs no separate treatment here.
#define DAGU_WIFI_PHY_STATUS_OFFSET   ((UINT32)0x0814u)
#define DAGU_WIFI_PHY_STATUS_BUSY     BIT(6)
#define DAGU_WIFI_PHY_STABILIZE_US    ((UINT32)1000u)   // vendor PHY_STABILIZATION_DELAY_US
#define DAGU_WIFI_PHY_POLLS           500u
#define DAGU_WIFI_PHY_POLL_US         100u
#define DAGU_WIFI_PHY_SEQ_LEN         99u
#define DAGU_WIFI_PHY_CTRL_PIPE_CBCR  ((UINT32)0x0006B02Cu)  // recorded after the PHY comes up

typedef struct DaguWifiPhyStep {
    UINT16 offset;   // PHY-window relative
    UINT8  value;
    UINT8  delayMs;  // every triplet in this board's DT carries delay 0
} DaguWifiPhyStep;

// qcom,phy-sequence, byte-for-byte from dagu fdt.dts (99 triplets, all delays 0). Step 0 writes
// the power-down control (0x840 = 3), step 97 the SW reset (0x800 = 0) and step 98 START_CONTROL
// (0x844 = 3); the middle 96 steps are the SERDES calibration the PHY needs for Gen2 x1.
static const DaguWifiPhyStep kDaguWifiPcie0PhySequence[DAGU_WIFI_PHY_SEQ_LEN] = {
    {0x0840u, 0x03u, 0u}, {0x0094u, 0x08u, 0u},
    {0x0154u, 0x34u, 0u}, {0x016Cu, 0x08u, 0u},
    {0x0058u, 0x0Fu, 0u}, {0x00A4u, 0x42u, 0u},
    {0x0110u, 0x24u, 0u}, {0x011Cu, 0x03u, 0u},
    {0x0118u, 0xB4u, 0u}, {0x010Cu, 0x02u, 0u},
    {0x01BCu, 0x11u, 0u}, {0x00BCu, 0x82u, 0u},
    {0x00D4u, 0x03u, 0u}, {0x00D0u, 0x55u, 0u},
    {0x00CCu, 0x55u, 0u}, {0x00B0u, 0x1Au, 0u},
    {0x00ACu, 0x0Au, 0u}, {0x00C4u, 0x68u, 0u},
    {0x00E0u, 0x02u, 0u}, {0x00DCu, 0xAAu, 0u},
    {0x00D8u, 0xABu, 0u}, {0x00B8u, 0x34u, 0u},
    {0x00B4u, 0x14u, 0u}, {0x0158u, 0x01u, 0u},
    {0x0074u, 0x06u, 0u}, {0x007Cu, 0x16u, 0u},
    {0x0084u, 0x36u, 0u}, {0x0078u, 0x06u, 0u},
    {0x0080u, 0x16u, 0u}, {0x0088u, 0x36u, 0u},
    {0x01B0u, 0x1Eu, 0u}, {0x01ACu, 0xCAu, 0u},
    {0x01B8u, 0x18u, 0u}, {0x01B4u, 0xA2u, 0u},
    {0x0050u, 0x07u, 0u}, {0x0010u, 0x01u, 0u},
    {0x001Cu, 0x31u, 0u}, {0x0020u, 0x01u, 0u},
    {0x0024u, 0xDEu, 0u}, {0x0028u, 0x07u, 0u},
    {0x0030u, 0x4Cu, 0u}, {0x0034u, 0x06u, 0u},
    {0x029Cu, 0x12u, 0u}, {0x0284u, 0x35u, 0u},
    {0x023Cu, 0x11u, 0u}, {0x051Cu, 0x03u, 0u},
    {0x0518u, 0x1Cu, 0u}, {0x0524u, 0x1Eu, 0u},
    {0x04E8u, 0x00u, 0u}, {0x04ECu, 0x0Eu, 0u},
    {0x04F0u, 0x4Au, 0u}, {0x04F4u, 0x0Fu, 0u},
    {0x05B4u, 0x04u, 0u}, {0x0434u, 0x7Fu, 0u},
    {0x0444u, 0x70u, 0u}, {0x0510u, 0x17u, 0u},
    {0x04D4u, 0x04u, 0u}, {0x04D8u, 0x07u, 0u},
    {0x0598u, 0xD4u, 0u}, {0x059Cu, 0x54u, 0u},
    {0x05A0u, 0xDBu, 0u}, {0x05A4u, 0x3Bu, 0u},
    {0x05A8u, 0x31u, 0u}, {0x0584u, 0x24u, 0u},
    {0x0588u, 0xE4u, 0u}, {0x058Cu, 0xECu, 0u},
    {0x0590u, 0x3Bu, 0u}, {0x0594u, 0x36u, 0u},
    {0x0570u, 0x3Fu, 0u}, {0x0574u, 0x3Fu, 0u},
    {0x0578u, 0xFFu, 0u}, {0x057Cu, 0x7Fu, 0u},
    {0x0580u, 0x14u, 0u}, {0x04FCu, 0x00u, 0u},
    {0x04F8u, 0xC0u, 0u}, {0x0460u, 0x30u, 0u},
    {0x0464u, 0x00u, 0u}, {0x05BCu, 0x0Cu, 0u},
    {0x04DCu, 0x1Bu, 0u}, {0x0408u, 0x0Cu, 0u},
    {0x0414u, 0x03u, 0u}, {0x05B8u, 0x30u, 0u},
    {0x09A4u, 0x01u, 0u}, {0x0C90u, 0x00u, 0u},
    {0x0C40u, 0x01u, 0u}, {0x0C48u, 0x01u, 0u},
    {0x0C50u, 0x00u, 0u}, {0x0CB4u, 0x33u, 0u},
    {0x0CBCu, 0x00u, 0u}, {0x0CE0u, 0x58u, 0u},
    {0x0CA4u, 0x0Fu, 0u}, {0x0048u, 0x90u, 0u},
    {0x0C1Cu, 0xC1u, 0u}, {0x0988u, 0x77u, 0u},
    {0x0998u, 0x0Bu, 0u}, {0x08DCu, 0x0Du, 0u},
    {0x09ECu, 0x12u, 0u}, {0x0800u, 0x00u, 0u},
    {0x0844u, 0x03u, 0u},
};

// ---------------------------------------------------------------------------------------------
// iATU outbound windows. The DWC core exposes one unrolled 0x200-byte register block per region
// (region n starts at n * 0x200), and Phase A only ever uses region 0 to reach the endpoint's
// config space. Register order is the one ipq/designware uses (PCIE_ATU_UNR_*).
#define DAGU_WIFI_ATU_REGION_STRIDE   ((UINT32)0x00000200u)
#define DAGU_WIFI_ATU_REGION_COUNT    ((UINT32)8u)
#define DAGU_WIFI_ATU_CR1             ((UINT32)0x0000u)  // region type
#define DAGU_WIFI_ATU_CR2             ((UINT32)0x0004u)  // bit 31 = region enable
#define DAGU_WIFI_ATU_LOWER_BASE      ((UINT32)0x0008u)
#define DAGU_WIFI_ATU_UPPER_BASE      ((UINT32)0x000Cu)
#define DAGU_WIFI_ATU_LOWER_LIMIT     ((UINT32)0x0010u)
#define DAGU_WIFI_ATU_LOWER_TARGET    ((UINT32)0x0014u)  // bus/dev/fn for a config region
#define DAGU_WIFI_ATU_UPPER_TARGET    ((UINT32)0x0018u)
#define DAGU_WIFI_ATU_UPPER_LIMIT     ((UINT32)0x0020u)
#define DAGU_WIFI_ATU_REGION_ENABLE   BIT(31)
#define DAGU_WIFI_ATU_TYPE_MEM        ((UINT32)0x00000000u)
#define DAGU_WIFI_ATU_TYPE_IO         ((UINT32)0x00000002u)
#define DAGU_WIFI_ATU_TYPE_CFG0       ((UINT32)0x00000004u)
#define DAGU_WIFI_ATU_TYPE_CFG1       ((UINT32)0x00000005u)
// Target encoding of a config region: bus [31:24], dev [23:19], fn [18:16].
#define DAGU_WIFI_ATU_TARGET_BUS_SHIFT 24u
#define DAGU_WIFI_ATU_TARGET_DEV_SHIFT 19u
#define DAGU_WIFI_ATU_TARGET_FN_SHIFT  16u
#define DAGU_WIFI_ATU_REGION0_TARGET  ((UINT32)0x01000000u)  // bus 1 / dev 0 / fn 0

// =============================================================================================
// Phase B: apps-SMMU, BAR0, MSI, MHI/BHI.
//
// Everything above stops at "the endpoint answers its config space". Phase B is the first code
// allowed to let the endpoint touch memory, so its numbers are grouped here, each next to the
// source that produced it. Two facts decide the whole shape (phase-b-design.md §2/§3):
//
//   * stream 0x1c01 must never be routed with S2CR.TYPE=BYPASS. On this SoC family a BYPASS
//     S2CR reads back as FAULT, and a stream with no valid stage-1 context aborts the whole
//     bus -- measured on this board as a ~20 s whole-machine reset.
//   * BAR0 does not exist until software assigns it, and the endpoint must not see the command
//     register's BUS_MASTER bit before Phase C has firmware + a channel to feed.
//
// Sources: dagu fdt.dts (apps-SMMU owned by package/_Qcom/smmu/QcomAppsSmmu.{h,cpp}, pcie0,
// pcie0_msi); driver/iommu/arm-smmu-regs.h (every SMMU offset and bit below);
// driver/bus/mhi/core/mhi_internal.h (MHI/BHI offsets); package/_Qcom/smmu/IoSmmuPgtable.h
// (canonical SM8250 Stage-1 CB image and LPAE leaf encoding); refs/other/...j716f (BAR0 sizing,
// MSI cap walk, BHI read sequence).
// ---------------------------------------------------------------------------------------------

// apps-SMMU: MMIO base, mapping, locking, and SMR/CB ownership live exclusively in the
// single-authority controller package/_Qcom/smmu/QcomAppsSmmu.{h,cpp} (never mapped directly by
// package/Wifi). GR1 = +0x1000; the context-bank array starts at +numpages*4096 (128 pages =>
// +0x80000) and ends at +0x80000 + 74*0x1000 = 0xCA000, fitting well inside the 1 MiB span.
#define DAGU_WIFI_SMMU_SIZE           ((UINT32)0x00100000u)
#define DAGU_WIFI_SMMU_GR1_OFFSET     ((UINT32)0x00001000u)

// GR0 global registers (arm-smmu-regs.h:27-100).
#define DAGU_WIFI_SMMU_SCR0           ((UINT32)0x0000u)  // read-only here (UFS owns it)
#define DAGU_WIFI_SMMU_ACR            ((UINT32)0x0010u)
#define DAGU_WIFI_SMMU_ID0            ((UINT32)0x0020u)
#define DAGU_WIFI_SMMU_ID1            ((UINT32)0x0024u)
#define DAGU_WIFI_SMMU_ID2            ((UINT32)0x0028u)
#define DAGU_WIFI_SMMU_GFSR           ((UINT32)0x0048u)
#define DAGU_WIFI_SMMU_GFSYNR0        ((UINT32)0x0050u)
#define DAGU_WIFI_SMMU_GFSYNR1        ((UINT32)0x0054u)
#define DAGU_WIFI_SMMU_GFSYNR2        ((UINT32)0x0058u)
#define DAGU_WIFI_SMMU_TLBIALLNSNH    ((UINT32)0x0068u)
#define DAGU_WIFI_SMMU_TLBGSYNC       ((UINT32)0x0070u)
#define DAGU_WIFI_SMMU_TLBGSTATUS     ((UINT32)0x0074u)
#define DAGU_WIFI_SMMU_SMR_BASE       ((UINT32)0x0800u)  // + 4*slot
#define DAGU_WIFI_SMMU_S2CR_BASE      ((UINT32)0x0C00u)  // + 4*slot
#define DAGU_WIFI_SMMU_CBAR_BASE      ((UINT32)0x1000u)  // window offset (GR1 + 0), + 4*bank
#define DAGU_WIFI_SMMU_CBFRSYNRA_BASE ((UINT32)0x1400u)  // window offset (GR1 + 0x400), + 4*bank
#define DAGU_WIFI_SMMU_CBA2R_BASE     ((UINT32)0x1800u)  // window offset (GR1 + 0x800), + 4*bank

#define DAGU_WIFI_SMMU_SCR0_CLIENTPD  BIT(0)
#define DAGU_WIFI_SMMU_ACR_CACHE_LOCK BIT(26)  // set => writes to SMR are silently dropped
#define DAGU_WIFI_SMMU_ID0_S1TS       BIT(30)
#define DAGU_WIFI_SMMU_ID0_S2TS       BIT(29)
#define DAGU_WIFI_SMMU_ID0_EXIDS      BIT(8)
#define DAGU_WIFI_SMMU_ID0_NUMSMRG_MASK ((UINT32)0xFFu)
#define DAGU_WIFI_SMMU_ID1_PAGESIZE   BIT(31)  // 0 => 4 KiB pages (this IP)
#define DAGU_WIFI_SMMU_ID1_NUMPAGENDXB_SHIFT 28u
#define DAGU_WIFI_SMMU_ID1_NUMPAGENDXB_MASK  ((UINT32)0x7u)
#define DAGU_WIFI_SMMU_ID1_NUMS2CB_SHIFT 16u
#define DAGU_WIFI_SMMU_ID1_NUMS2CB_MASK ((UINT32)0xFFu)
#define DAGU_WIFI_SMMU_ID1_NUMCB_MASK ((UINT32)0xFFu)
#define DAGU_WIFI_SMMU_ID2_PTFS_4K    BIT(12)
#define DAGU_WIFI_SMMU_ID2_IAS_SHIFT  0u
#define DAGU_WIFI_SMMU_ID2_IAS_MASK   ((UINT32)0xFu)
#define DAGU_WIFI_SMMU_TLBGSTATUS_GSACTIVE BIT(0)
// The SMR/S2CR/context-bank ceiling: 256 of each is the architectural maximum the 8-bit index
// fields allow, so the scan buffers below can be fixed-size.
#define DAGU_WIFI_SMMU_MAX_SMR        256u
#define DAGU_WIFI_SMMU_MAX_CB         256u
#define DAGU_WIFI_SMMU_BANK_WORDS     (DAGU_WIFI_SMMU_MAX_CB / 32u)

// Stream mapping registers (arm-smmu-regs.h:110-135). EXIDS=0 on this IP, so SMR carries VALID
// and the S2CR must not carry EXIDVALID.
#define DAGU_WIFI_SMMU_SMR_VALID      BIT(31)
#define DAGU_WIFI_SMMU_SMR_MASK_SHIFT 16u
#define DAGU_WIFI_SMMU_SID_MASK       ((UINT32)0x7FFFu)
#define DAGU_WIFI_SMMU_S2CR_CBNDX_MASK ((UINT32)0xFFu)
#define DAGU_WIFI_SMMU_S2CR_SHCFG_SHIFT 8u
#define DAGU_WIFI_SMMU_S2CR_SHCFG_NSH ((UINT32)0x3u)
#define DAGU_WIFI_SMMU_S2CR_EXIDVALID BIT(10)
#define DAGU_WIFI_SMMU_S2CR_TYPE_SHIFT 16u
#define DAGU_WIFI_SMMU_S2CR_TYPE_MASK ((UINT32)0x3u)
#define DAGU_WIFI_SMMU_S2CR_TYPE_TRANS ((UINT32)0x0u)  // the only value we ever write
#define DAGU_WIFI_SMMU_S2CR_TYPE_FAULT ((UINT32)0x2u)  // recorded, never written

// Context-bank registers (arm-smmu-regs.h:137-160), all CBn-relative.
#define DAGU_WIFI_SMMU_CB_SCTLR       ((UINT32)0x0000u)
#define DAGU_WIFI_SMMU_CB_ACTLR       ((UINT32)0x0004u)
#define DAGU_WIFI_SMMU_CB_TTBCR2      ((UINT32)0x0010u)
#define DAGU_WIFI_SMMU_CB_TTBR0       ((UINT32)0x0020u)
#define DAGU_WIFI_SMMU_CB_TTBR1       ((UINT32)0x0028u)
#define DAGU_WIFI_SMMU_CB_TTBCR       ((UINT32)0x0030u)
#define DAGU_WIFI_SMMU_CB_S1_MAIR0    ((UINT32)0x0038u)
#define DAGU_WIFI_SMMU_CB_S1_MAIR1    ((UINT32)0x003Cu)
#define DAGU_WIFI_SMMU_CB_FSR         ((UINT32)0x0058u)  // W1C
#define DAGU_WIFI_SMMU_CB_FAR         ((UINT32)0x0060u)
#define DAGU_WIFI_SMMU_CB_FSYNR0      ((UINT32)0x0068u)
#define DAGU_WIFI_SMMU_CB_S1_TLBIALL  ((UINT32)0x0618u)
#define DAGU_WIFI_SMMU_CB_TLBSYNC     ((UINT32)0x07F0u)
#define DAGU_WIFI_SMMU_CB_TLBSTATUS   ((UINT32)0x07F4u)

// The context-bank registers a readback is judged by, in the order the sequence installs them. The
// index is the identity the `bctx` diagnostic prints ("reg=sctlr#6"), because a name alone cannot
// tell whether a mismatch was in the register or in the write-order slot. MAIR1 is written 0 and is
// recorded but never required, so it has no index of its own.
#define DAGU_WIFI_CB_REG_NONE  ((UINT32)0xFFFFFFFFu)
#define DAGU_WIFI_CB_REG_CBA2R ((UINT32)0u)
#define DAGU_WIFI_CB_REG_CBAR  ((UINT32)1u)
#define DAGU_WIFI_CB_REG_TTBCR2 ((UINT32)2u)
#define DAGU_WIFI_CB_REG_TTBCR ((UINT32)3u)
#define DAGU_WIFI_CB_REG_TTBR0 ((UINT32)4u)
#define DAGU_WIFI_CB_REG_MAIR0 ((UINT32)5u)
#define DAGU_WIFI_CB_REG_SCTLR ((UINT32)6u)
#define DAGU_WIFI_CB_REG_COUNT ((UINT32)7u)

// The CB image. Every value is copied from the context that already translates on this board
// (A650Smmu.cpp:392-445) and from the same-silicon j716f reference; the two agree bit for bit.
//   CBAR  Type=1 (S1_TRANS_S2_BYPASS; this IP has no stage-2 bank), BPSHCFG=NSH, S1_MEMATTR=0xF
//   TTBCR2  AS=1, PS=1 -> 36-bit output
//   TTBCR   TG0=4K, T0SZ=32 (4 GiB VA), SH0=outer, IRGN0=ORGN0=NC, EPD1=1 -- T0SZ is the one
//           field that may change at run time: IDR2.IAS/OAS read as 36-bit on this board, so an
//           arena the 4 GiB window cannot hold is mapped with T0SZ=28 (36-bit VA) instead; see
//           daguWifiSmmuCbTtbcr()
//   MAIR0   0xFF44: Attr0=0x44 Normal-NC, Attr1=0xFF Normal-WB-RW-Alloc
//   SCTLR   M|TRE|AFE|CFRE|CFIE|HUPCF|ASIDPNE, CFCFG=0 (fault instead of stall)
#define DAGU_WIFI_SMMU_CBAR_VALUE     dagu_qcom::IoSmmuCbFormat::kCbarStage1Bypass
#define DAGU_WIFI_SMMU_CBAR_TYPE_S1_TRANS_S2_BYPASS ((UINT32)0x1u)
// CBAR field decode (arm-smmu-regs.h:140-156). The ownership test needs exactly two of these:
// VMID (a stage-2 owner picked the bank) and TYPE (2/3 encode a stage-2 intent that a reset or an
// XBL handoff of a stage-1-only block cannot produce). The bypass shape XBL leaves behind is
// TYPE=1 with every other field zero, i.e. CBAR == 0x00010000.
#define DAGU_WIFI_SMMU_CBAR_VMID_MASK  ((UINT32)0x000000FFu)
#define DAGU_WIFI_SMMU_CBAR_TYPE_SHIFT 16u
#define DAGU_WIFI_SMMU_CBAR_TYPE_MASK ((UINT32)0x3u)
#define DAGU_WIFI_SMMU_CBAR_TYPE_S1_TRANS_S2_FAULT ((UINT32)0x2u)
#define DAGU_WIFI_SMMU_CBAR_TYPE_S1_TRANS_S2_TRANS ((UINT32)0x3u)
#define DAGU_WIFI_SMMU_CBA2R_RW64     dagu_qcom::IoSmmuCbFormat::kCba2rVa64
#define DAGU_WIFI_SMMU_CB_TTBCR2_VALUE dagu_qcom::IoSmmuCbFormat::kTtbcr2Asid16Ps36
#define DAGU_WIFI_SMMU_CB_TTBCR_VALUE dagu_qcom::IoSmmuCbFormat::kTtbcrVa32
#define DAGU_WIFI_SMMU_CB_TTBCR_T0SZ_MASK dagu_qcom::IoSmmuCbFormat::kTtbcrT0szMask  // T0SZ lives in TTBCR[5:0]
#define DAGU_WIFI_SMMU_CB_MAIR0_VALUE dagu_qcom::IoSmmuCbFormat::kMair0Default
#define DAGU_WIFI_SMMU_CB_SCTLR_VALUE dagu_qcom::IoSmmuCbFormat::kSctlrStage1Enable
// B-1 (pass-through): the same image with SCTLR.M cleared. Still a translating CB, never BYPASS.
#define DAGU_WIFI_SMMU_CB_SCTLR_PASSTHROUGH dagu_qcom::IoSmmuCbFormat::kSctlrStage1Passthrough
#define DAGU_WIFI_SMMU_CB_SCTLR_M     dagu_qcom::IoSmmuCbFormat::kSctlrM
// CBn.FSR: which bits *are* a fault, and which only describe one. The layout is the architecture's
// (arm-smmu-regs.h:244-258; SMMUv2 IHI 0062 §15.5.9 SMMU_CBn_FSR):
//   [31] MULTI   more than one fault occurred while this record was live
//   [30] SS      the context is stalled (read-only; 0 here, CFCFG=0 makes faults terminate)
//   [11] AFR     this record was produced asynchronously -- a qualifier, not a fault class
//   [10] PTWF    a walk fault on a translation table access -- also a qualifier, not a class
//   [8]  UUT     unrecoverable upstream transaction
//   [7]  ASF     address size fault
//   [6]  TLBLKF  TLB lock fault
//   [5]  TLBMCF  TLB match conflict fault
//   [4]  EF      external fault
//   [3]  PF      permission fault
//   [2]  AFF     access flag fault
//   [1]  TF      translation fault
// FSR_FAULT is exactly the set the kernel calls a fault (arm-smmu-regs.h:255-258, tested as
// `fsr & FSR_FAULT` at arm-smmu.c:2013 and 2058) and it is *also* the value the kernel clears the
// register with (arm-smmu.c:4876) -- never all ones. AFR/PTWF are status bits: a bit that is not a
// fault must not be read as one, and writing all ones is not a documented clear.
//   v71: CB72.FSR read 0x400 -- PTWF alone, with TF/AFF/PF/EF/ASF/UUT all zero, sGFSR=0 and the
//   endpoint's BUS_MASTER still clear (the BHI doorbell had never been written). That is a walk-fault
//   *record* left behind before this phase owned the bank, not a translation fault; judging
//   `fsr != 0` refused BUS_MASTER on it (`cstg=5 cerr=-66 cfail=0x800`).
#define DAGU_WIFI_SMMU_CB_FSR_TF      BIT(1)
#define DAGU_WIFI_SMMU_CB_FSR_PF      BIT(3)
#define DAGU_WIFI_SMMU_CB_FSR_PTWF    BIT(10)
#define DAGU_WIFI_SMMU_CB_FSR_AFR     BIT(11)
#define DAGU_WIFI_SMMU_CB_FSR_SS      BIT(30)
#define DAGU_WIFI_SMMU_CB_FSR_MULTI   BIT(31)
#define DAGU_WIFI_SMMU_CB_FSR_FAULT   dagu_qcom::IoSmmuCbFormat::kFsrFaultMask
// What the readback check owns, and what this IP is allowed to answer instead. Both tolerances are
// measured facts about the MMU-500 in this phone family (SM8250), not preferences, and the missing
// one is what `bstg=5 berr=-28` was: the image was written correctly, the IP simply may drop or add
// a bit, and an exact whole-word compare calls that a broken context bank.
//
//   * SCTLR: M|TRE|AFE|CFRE|CFIE|HUPCF must read back as written, S1_ASIDPNE (bit 12) may read 0.
//     The tb371fc kit on this SoC family records exactly that as "int-009" -- it writes 0x1167 and
//     reads 0x167 -- and Linux writes the bit without ever reading it back (arm-smmu.c:2395-2400).
//     ASIDPNE only claims the ASID is not shared with another bank: a property of our lease on the
//     bank, not of the translation, so losing it is not a reason to refuse the bank.
//   * TTBCR2: TBI0|TBI1 (bits 5/6) may read 1. Same kit, "int-008": writes 0x38011, reads 0x38071.
//     Top-byte-ignore on a device address whose bits [63:36] are zero (our arena is below 2^36 by
//     construction, see DAGU_WIFI_PT_MAX_PA) cannot change one translation.
// Everything outside those masks is reserved or implementation-defined and is never compared: the
// handoff image on this board really does read back reserved SCTLR bits (v66 read CB72
// SCTLR=0x1e79471a with M clear), so the check has to be about fields, not about a word.
#define DAGU_WIFI_SMMU_CB_SCTLR_CHECK_MASK  dagu_qcom::IoSmmuCbFormat::kSctlrCheckMask  // M|TRE|AFE|CFRE|CFIE|HUPCF
#define DAGU_WIFI_SMMU_CB_SCTLR_ASIDPNE     dagu_qcom::IoSmmuCbFormat::kSctlrAsidPne    // written 1, may read 0 (int-009)
#define DAGU_WIFI_SMMU_CB_TTBCR2_TBI_MASK   dagu_qcom::IoSmmuCbFormat::kTtbcr2TbiMask   // written 0, may read 1 (int-008)
// CBAR.Type (bits [17:16]) is the only field that changes what the bank *does*: 1 makes it a
// stage-1 translator with stage-2 bypass, which is the only shape this IP can run (ID1.NUMS2CB=0).
// BPSHCFG and S1_MEMATTR ride along because ARM's own driver writes them (arm-smmu.c:2326-2331);
// they are hints for bypass transactions whose result is recorded, never a reason to fail.
#define DAGU_WIFI_SMMU_CBAR_TYPE_FIELD      \
    ((UINT32)(DAGU_WIFI_SMMU_CBAR_TYPE_MASK << DAGU_WIFI_SMMU_CBAR_TYPE_SHIFT))
#define DAGU_WIFI_SMMU_CBAR_CHECK_MASK      DAGU_WIFI_SMMU_CBAR_TYPE_FIELD
// TTBR0 is only meaningful in [55:12]: ASID in [55:48], table base in [47:12]. Bits [11:0] and
// [63:56] are RES0, so a difference there is not a difference in what the walker will read.
#define DAGU_WIFI_SMMU_CB_TTBR0_CHECK_MASK  ((UINT64)0x00FFFFFFFFFFFFF000ULL)
// CBA2R bit 0 (RW64/VA64) is the whole point of writing the register: it selects 64-bit CB
// registers, which TTBR0's ASID above bit 47 depends on. The VMID field is meaningless here --
// this IP has no stage-2 banks at all -- so it is recorded and not required.
#define DAGU_WIFI_SMMU_CBA2R_CHECK_MASK     dagu_qcom::IoSmmuCbFormat::kCba2rVa64
#define DAGU_WIFI_SMMU_CB_TTBCR_CHECK_MASK  DAGU_WIFI_SMMU_CB_TTBCR_T0SZ_MASK  // field, not whole word
#define DAGU_WIFI_SMMU_CB_ACTLR_CPRE  dagu_qcom::IoSmmuCbFormat::kActlrCpre  // MMU-500 errata 841119/826419: clear after SCTLR.M
#define DAGU_WIFI_SMMU_ASID          ((UINT64)2u)  // 1 belongs to the GPU context on its own SMMU

// Stage-1 page tables: AArch64 VMSA, 4 KiB granule. Two T0SZ values are supported because an
// identity map (device VA == device PA) can only express addresses inside the stage-1 VA space, and
// on a 6 GiB machine the 8 MiB arena does not always fit the 4 GiB window:
//   T0SZ=32 -- 4 GiB VA, L1 index VA[31:30] (4 entries); the value the GPU context runs today.
//   T0SZ=28 -- 36-bit VA, L1 index VA[35:30] (64 entries); what IDR2.IAS/OAS (36-bit on this IP)
//              already permits, and the geometry the arena falls back to when it lands high.
// L2 [29:21] and L3 [20:12] are the same in both; a leaf is pa | 0xE43
// (valid|AttrIndx=0|SH=outer|AF|nG|AP[1]=1), the value that already works on this board
// (A650SmmuPageTable.h:18-24, kLeafUnpriv = 0xE43).
//
// AP[1] (bit 6) is why this is 0xE43 and not the 0xE03 this file used to carry. AP[2:1] = 0b00 is
// privileged-only: every access the SMMU makes for an unprivileged requester -- which is what the
// QCA6390's own firmware-side masters are -- is then a permission fault, and the walker reports it
// as a stage-1 fault *through a leaf that is otherwise perfect*. That is exactly the shape of the
// fault this phase kept reading (FSR with no AFF/PF bit set, FAR naming a page that maps fine), so
// the leaf is made unprivileged the way Linux makes it: io-pgtable-arm.c:558-566 writes
// ARM_LPAE_PTE_AP_UNPRIV (BIT(6)) into every non-kernel stage-1 leaf, and this repo's GPU table
// already ships both encodings side by side (A650SmmuPageTable.h kLeafPriv/kLeafUnpriv).
#define DAGU_WIFI_PT_PAGE_SHIFT       dagu_qcom::kPageShift
#define DAGU_WIFI_PT_PAGE_BYTES       ((UINT32)dagu_qcom::kPageBytes)
#define DAGU_WIFI_PT_L1_SHIFT         dagu_qcom::kL1Shift
#define DAGU_WIFI_PT_L2_SHIFT         dagu_qcom::kBlockShift
#define DAGU_WIFI_PT_L3_SHIFT         dagu_qcom::kPageShift
#define DAGU_WIFI_PT_T0SZ_32          ((UINT32)32u)    // 64 - 32 = 32-bit VA (4 GiB)
#define DAGU_WIFI_PT_T0SZ_28          ((UINT32)28u)    // 64 - 28 = 36-bit VA (64 GiB)
#define DAGU_WIFI_PT_L1_ENTRIES_4G    4u               // T0SZ=32: VA[31:30]
#define DAGU_WIFI_PT_L1_ENTRIES_36B   64u              // T0SZ=28: VA[35:30]
#define DAGU_WIFI_PT_L1_INDEX_MASK    ((UINT32)0x3Fu) // the wider geometry's index field
#define DAGU_WIFI_PT_L2_ENTRIES       dagu_qcom::kEntriesPerTable
#define DAGU_WIFI_PT_L3_ENTRIES       dagu_qcom::kEntriesPerTable
#define DAGU_WIFI_PT_INDEX_MASK       dagu_qcom::kIndexMask
#define DAGU_WIFI_PT_TABLE_DESC_BITS  dagu_qcom::kDescTypeTable
#define DAGU_WIFI_PT_LEAF_BITS        dagu_qcom::kLeafGpuUnpriv
#define DAGU_WIFI_PT_MAX_PA           (1ULL << 36)  // IAS/OAS are 36-bit on this IP
// TTBCR.T0SZ=32 (the value this board's GPU context runs) means stage-1 VA is 4 GiB; T0SZ=28 means
// 36-bit VA. An identity map has to live inside whichever limit the arena's own physical address
// chose (daguWifiPtT0szFor()), which is why the arena allocation asks for a low address first and
// only then widens (DAGU_WIFI_DMA_MASK_4GIB / DAGU_WIFI_DMA_MASK_36BIT).
#define DAGU_WIFI_PT_VA_LIMIT_4G      (1ULL << 32)
#define DAGU_WIFI_PT_VA_LIMIT_36B     (1ULL << 36)

// The device-visible window the arena is *translated* into: IOVA 0xA0000000 -> whatever physical
// memory the allocator returned (0x156b00000 on `v72`), fixed, one geometry (T0SZ=32), always inside
// 32 bits.
//
// Why this exists rather than the identity map the first attempts built. Every address this
// endpoint's firmware ever sees -- BHI_IMGADDR/BHI_IMGSIZE, every BHIe vector-table entry, the MHI
// event/command ring bases, the MHI CCABAP/ECABAP/CRCBAP array bases, and the MSI Message Address --
// comes out of a QCA6390 register whose documented field is 32 bits wide, and both implementations
// that boot this chip keep every one of those addresses under 4 GiB:
//   * Android `cnss` on this same board (`v72` dmesg): `smmu_iova_start: 0x00000000a0000000,
//     smmu_iova_len: 0x10000000` -- a 32-bit IOVA window, translated to 64-bit PA by CB72 stage-1.
//   * j716f: an SMMU *bypass* plus DMA buffers allocated with a 32-bit physical mask
//     (J716fWcnProbe.cpp:1873-1890), so its identity map is only ever 32 bits wide.
// The identity map satisfied neither: on `v72` it handed BHI_IMGADDR = 0x00000156b00000, the PBL's
// transfer never completed, and BHI_STATUS then read all-ones while config space kept answering.
//
// So the input side of the translation is a constant and the output side is free: T0SZ=32 (4 GiB VA,
// L1 index VA[31:30] = 2), leaf = PA | 0xE43. One window, one geometry, no address-bound fallout --
// and the MSI sink lands at 0xA07FF000, which a 32-bit Message Address *can* name.
#define DAGU_WIFI_IOVA_BASE           ((UINT64)0x00000000A0000000ULL)
#define DAGU_WIFI_IOVA_BYTES          ((UINT64)0x0000000010000000ULL)  // cnss' 256 MiB window
#define DAGU_WIFI_IOVA_END            (DAGU_WIFI_IOVA_BASE + DAGU_WIFI_IOVA_BYTES)
// The two arena sizes, stated here because the page-table pool below is sized from the larger one --
// and because "which arena" is a property of the *window* (T0SZ=32 maps 4 GiB; the arena has to fit
// inside it), not of the allocator's mood. Phase B/C-1 ran in 8 MiB, which is all a BHI handover
// needs; Phase C-2 adds the firmware's own DDR/CALDB regions, m3.bin at +0x700000 and 48 IPCR
// buffers, and the reference refuses to start it in less than 32 MiB
// (J716fWcnProbe.cpp:2776-2779). The v2 window is 0xA0000000..0xA4000000: 64 MiB, still inside the
// one 1 GiB L2 the 256 MiB IOVA window already covers.
#define DAGU_WIFI_ARENA_V1_BYTES      ((UINT32)0x00800000u)  // 8 MiB: Phase B's default arena
#define DAGU_WIFI_ARENA_V2_BYTES      ((UINT32)0x04000000u)  // 64 MiB: the Phase C-2 arena
#define DAGU_WIFI_ARENA_V2_MIN_BYTES  ((UINT32)0x02000000u)  // 32 MiB: C-2's floor
// Pool sizing. A 4 KiB table holds 512 descriptors: one L2 (2nd level) covers 1 GiB and one L3
// covers 2 MiB. The arena is *placed* in VA contiguously (segment s lives at vaBase + s*segBytes, in
// every arena shape), so what the map needs is decided by the window's own size and not by how many
// pieces the memory arrived in:
//   root                                        1 page
//   one L2 per distinct 1 GiB window            <= 2   (the 64 MiB v2 window is inside one)
//   one L3 per distinct 2 MiB window            <= 32  (64 MiB / 2 MiB) + 1 for a straddle
// for a worst case of 36 pages. The bound is stated in terms of the arena's maximum size
// (DAGU_WIFI_ARENA_V2_BYTES) rather than the segment cap, because a segment that starts on a
// 512 KiB boundary can straddle a 2 MiB boundary at most once -- and the segment sizes the
// allocator actually produces (512 KiB, 4, 8, 16, 32, 64 MiB) never do, since every one of them
// divides 2 MiB. The +1s are slack for a geometry that would, so a future arena shape cannot
// silently make the builder run out of tables (it returns false rather than writing a partial map).
//
// Each page is allocated on its own (DaguWifiPhaseB.cpp: allocatePool): the walker reaches a table by
// its physical base, so the pool does not have to be contiguous, and a single 4 KiB page is the one
// size a fragmented 6 GiB machine can always serve. DAGU_WIFI_PT_POOL_BYTES is only the total budget
// (one diagnostic number, 144 KiB); the kernel build verifies it against the array sizes.
#define DAGU_WIFI_PT_POOL_L2_MAX      2u
#define DAGU_WIFI_PT_POOL_L3_MAX      ((DAGU_WIFI_ARENA_V2_BYTES / (1u << DAGU_WIFI_PT_L2_SHIFT)) + 1u)
#define DAGU_WIFI_PT_POOL_TABLES \
    (1u + DAGU_WIFI_PT_POOL_L2_MAX + DAGU_WIFI_PT_POOL_L3_MAX)
#define DAGU_WIFI_PT_POOL_BYTES       (DAGU_WIFI_PT_POOL_TABLES * DAGU_WIFI_PT_PAGE_BYTES)

// stream identity. fdt.dts:10836-10837: qcom,smmu-sid-base = <0x1c00>; iommu-map maps RID 0x100
// (bus1/dev0/fn0) to SID 0x1c01. The vendor hardware does not derive SID from RID: PARF keeps a
// 256-entry CRC8-indexed table, and the driver writes pcie_sid = smmu_sid - smmu_sid_base.
#define DAGU_WIFI_EP_SID              ((UINT32)0x1C01u)
#define DAGU_WIFI_SMMU_SID_BASE       ((UINT32)0x1C00u)
#define DAGU_WIFI_EP_PCIE_SID         ((UINT32)0x01u)
#define DAGU_WIFI_EP_BDF              ((UINT16)0x0100u)  // bus 1 / dev 0 / fn 0, big-endian in the CRC
#define DAGU_WIFI_BDF_SID_TABLE_ENTRIES 256u
#define DAGU_WIFI_BDF_SID_ENTRY(bdf, sid) \
    ((((UINT32)(bdf)) << 16) | (((UINT32)(sid) & 0xFFu) << 8))  // NEXT stays 0

// PCIe TBU 0x151A1000 (fdt.dts:11963-11967, stream range 0x1c00 + 0x400). Only used by the
// fallback when an SMR write does not stick (smmu-programming.md §6/§12).
#define DAGU_WIFI_TBU_BASE            0x151A1000ULL
#define DAGU_WIFI_TBU_SIZE            ((UINT32)0x00001000u)
#define DAGU_WIFI_TBU_HALT_REG        ((UINT32)0x00000000u)
#define DAGU_WIFI_TBU_HALT_BIT        BIT(16)
#define DAGU_WIFI_TBU_ACK_REG         ((UINT32)0x00000020u)
#define DAGU_WIFI_TBU_ACK_BIT         BIT(1)
#define DAGU_WIFI_TBU_POLLS           100u    // 100 ms at 1 ms per poll (vendor uses 0x186a0 us)
#define DAGU_WIFI_TBU_POLL_MS         1u

// BAR0. Lead's allocation is 0x61000004: a 16 MiB window at the natural 16 MiB alignment inside
// the prefetchable MEM aperture 0x60300000..0x63FFFFFF (fdt.dts:10805); bit 2 of the low nibble is
// the "64-bit BAR" flag the sizing probe reports. 16 MiB is a *reservation*: the size probe decides
// what the core actually decodes, and `v67` answered 0x00100000 -- the QCA6390 decodes 1 MiB, not
// 16. Everything sized off the BAR (the iATU outbound region, the register mapping, the MHI/BHI
// bounds) therefore uses the measured bar0Size; this constant is only the ceiling the run refuses
// to exceed, so a part that decodes more than the aperture we reserved cannot be mapped over the
// neighbouring device's window. The *base* is DAGU_WIFI_BAR0_BASE, not the config readback: the
// readback is the config dword with the flag nibble in it (0x61000004), and mapping from that value
// shifts every register access by four bytes -- the window select misses 0x310C and the chip answers
// all ones (daguWifiBarBase() in DaguWifiPhaseC.h is the mask; `v69`: rom=0xffffffff, cerr=-65).
#define DAGU_WIFI_BAR0_BASE           0x61000000ULL
#define DAGU_WIFI_BAR0_SIZE           ((UINT32)0x01000000u)
#define DAGU_WIFI_CFG_COMMAND         ((UINT32)0x0004u)
#define DAGU_WIFI_CFG_BAR0            ((UINT32)0x0010u)
#define DAGU_WIFI_CFG_BAR0_HIGH       ((UINT32)0x0014u)
#define DAGU_WIFI_CFG_CAPABILITY      ((UINT32)0x0034u)
#define DAGU_WIFI_BAR_FLAG_MASK       ((UINT32)0x0000000Fu)
#define DAGU_WIFI_BAR_FLAG_64BIT      BIT(2)

// MSI, Phase B shape: point the endpoint's MSI at a private 4 KiB sink page and enable 4 vectors
// (MHI needs 0..2). Nothing here touches the GIC: the 32 pcie0_msi SPIs (0x300..0x31F) stay
// unmapped until Phase C installs a handler, so a vector can never arrive with nobody to ack it.
#define DAGU_WIFI_MSI_CAP_ID          ((UINT32)0x05u)
#define DAGU_WIFI_PCIE_CAP_ID         ((UINT32)0x10u)
#define DAGU_WIFI_MSI_CAP_ADDR        ((UINT32)0x0004u)  // Message Address low
#define DAGU_WIFI_MSI_CAP_ADDR_HIGH   ((UINT32)0x0008u)  // Message Address high (64-bit) / Data (32-bit)
#define DAGU_WIFI_MSI_CAP_DATA        ((UINT32)0x000Cu)  // Message Data (64-bit only)
#define DAGU_WIFI_MSI_CAP_DATA32      ((UINT32)0x0008u)
#define DAGU_WIFI_MSI_CAP_CONTROL64   BIT(7)          // "64-bit address capable", in the cap's high dword
#define DAGU_WIFI_MSI_MME_EXPONENT    2u              // 2^2 = 4 vectors
#define DAGU_WIFI_MSI_MME_SHIFT       4u              // Message Control bits[6:4]
#define DAGU_WIFI_MSI_ENABLE          BIT(0)          // Message Control bit 0
#define DAGU_WIFI_MSI_MME_MASK        ((UINT32)0x00000070u)
#define DAGU_WIFI_PCIE_CAP_LINK_CTRL  ((UINT32)0x0010u)
// Device Control (low half) | Device Status (high half), i.e. the dword at cap+0x04. Device Status bit
// 3 is "Unsupported Request Detected": it is the one bit that tells a UR the *endpoint* raised apart
// from a completed-but-wrong transfer, and it is only ever set on a real failure path (F6). The record
// keeps the Status *half* (the dword shifted down), so the constant below is bit 3 of that half.
#define DAGU_WIFI_PCIE_CAP_DEV_CTRL_STATUS ((UINT32)0x0004u)
#define DAGU_WIFI_PCIE_DEVSTA_UR_DETECTED  BIT(3)
// A config-space capability offset has to be a dword offset in the first 256 bytes, so the walk below
// can never leave the region the iATU maps.
#define DAGU_WIFI_CFG_CAP_LIMIT       ((UINT32)0x00000100u)
#define DAGU_WIFI_PCIE_LINK_CTRL_ASPM_MASK ((UINT32)0x3u)  // L0s | L1; off during firmware load
#define DAGU_WIFI_MSI_SINK_BYTES      ((UINT32)0x00001000u)
#define DAGU_WIFI_MSI_CAP_WALK_GUARD  48u
#define DAGU_WIFI_CFG_FIRST_CAP       ((UINT32)0x40u)

// CPU-side DMA arena for the firmware handover. Phase B builds the stage-1 window for it; the
// QCA6390 SBL is split into 512 KiB image segments, and Phase C-2's layout needs 64 MiB of it.
// Alignment: page alignment is all the stage-1 map needs (the builder emits 4 KiB leaves), so the
// 2 MiB block metric is a property of wherever the block lands, not a requirement.
//
// The arena is described as *segments* (daguWifiPhaseB.h: arenaPa[]/arenaSegs) because every shape
// it can take is expressible that way:
//   - one physically contiguous block          -> 1 segment of DAGU_WIFI_ARENA_V1_BYTES (8 MiB);
//   - the 64 MiB v2 arena                      -> 128 x 512 KiB (its 32 MiB floor: 64 x 512 KiB);
//   - the v1 request                           -> 1 x 8 MiB, then 16 x 512 KiB.
//
// There is no 4 MiB rung, and that is load-bearing rather than an omission. Phase C-1 accepts a unit
// of at least 8 MiB (the whole C-1 layout lives in unit 0) or a unit of exactly 512 KiB (one BHI
// segment per unit, the meta block in the last unit); a 4 MiB unit is neither, so it could only ever
// be rejected by C-1 with DAGU_WIFI_C_ERR_LAYOUT after Phase B had already succeeded -- a rung that
// costs a boot. The v2 ladder is therefore 512 KiB from top to bottom.
// The cap is 128 because that is 64 MiB / 512 KiB: the top rung is the same 512 KiB unit the BHI
// download protocol already needed one base address per, so it is the block size the allocator asks
// a booted machine for, at 64 MiB and at the 32 MiB floor.
//
// 512 KiB is not a preference, it is the only ask that returns. `v79` asked for 64 MiB, then 32, then
// 16, and the 64 MiB request never returned -- the VM compressor would not finish the run and the USB
// command thread that called it stayed hung (`wifi.phasec2` dead, device still enumerated). `v80`
// opened with 8 x 8 MiB and found that on the running 6 GiB iPadOS no 2048-page run is left either:
// the first two or three blocks arrived and the rest paid `cpm_allocate` -- three passes over all of
// DRAM plus up to two `zone_gc()`s under the global lock -- once per segment, which is the same hang
// with a smaller number in it. 512 KiB is 128 pages, which the same machine serves immediately, so
// the v2 ladder asks for nothing larger: 128 x 512 KiB -> 64 x 512 KiB (the 32 MiB floor) -> the v1
// tail (16 x 512 KiB). The v1 request keeps its 1 x 8 MiB first rung -- the size `v76`/`v77` served
// in milliseconds, and what `wifi.phaseb` has always defaulted to -- so its own boots stay unchanged.
#define DAGU_WIFI_DMA_BYTES           DAGU_WIFI_ARENA_V1_BYTES  // the v1 arena: 8 MiB total
#define DAGU_WIFI_DMA_ALIGN           ((UINT32)0x00001000u)  // the 4 KiB page the walker maps
#define DAGU_WIFI_ARENA_SEG_BYTES     ((UINT32)0x00080000u)  // 512 KiB: one BHI firmware segment
#define DAGU_WIFI_ARENA_SEG_COUNT \
    (DAGU_WIFI_ARENA_V2_BYTES / DAGU_WIFI_ARENA_SEG_BYTES)  // 128: 64 MiB in 512 KiB units
// Physical address masks handed to allocDma(). These are address *masks* in XNU's own sense
// (IOBufferMemoryDescriptor::inTaskWithPhysicalMask: every set bit is an address bit that may be
// non-zero), not sizes:
//   0x00000000FFFFF000 -- strictly below 4 GiB, the limit of an identity map under T0SZ=32, and
//                          what the MSI Message Address needs when the capability is 32-bit.
//   0x0000000FFFFFF000 -- the SMMU's 36-bit IAS/OAS (IDR2 readback 0x00005111 on this board).
// Which mask is asked for first is part of the `v80` fix, not a detail. The arena and the page-table
// pool live behind the CB's 36-bit IAS/OAS and are published to the device through the fixed
// 0xA0000000 window, so the physical block may be anywhere inside 36 bits and the run keeps the
// stage-1 geometry at T0SZ=32 (the *input* side is the window, not the block). On a booted 6 GiB
// machine the sub-4 GiB region is the fragmented one, so a 4 GiB request is the one that goes into
// `cpm_allocate` -- three passes over all of DRAM plus up to two `zone_gc()`s -- and comes back -26:
// asking it first, per segment, is what hung the USB command thread. Those two callers therefore ask
// for the 36-bit mask first and do not re-ask after a refusal; the MSI sink keeps the low-first order
// because a 32-bit Message Address needs a low block. A rejected (returned but unusable) block is
// released, so a rejection is never a leak.
#define DAGU_WIFI_DMA_MASK_4GIB       ((UINT64)0x00000000FFFFF000ULL)
#define DAGU_WIFI_DMA_MASK_36BIT      ((UINT64)0x0000000FFFFFF000ULL)
#define DAGU_WIFI_DMA_MASK_BITS_LOW   12u   // the page offset shared by both masks
#define DAGU_WIFI_DMA_ALLOC_TRIES     2u   // bound on allocDma() calls per allocation: one per mask
                                            // (sink), or one 36-bit pass plus at most one re-ask after a
                                            // rejected block (arena/pool; a refusal stops at the first)
// MHI/BHI register map (mhi_internal.h:13-63,169-190). All BAR0-relative.
#define DAGU_WIFI_MHI_REGLEN          ((UINT32)0x0000u)
#define DAGU_WIFI_MHI_VER             ((UINT32)0x0008u)
#define DAGU_WIFI_MHI_CFG             ((UINT32)0x0010u)
#define DAGU_WIFI_MHI_CHDBOFF         ((UINT32)0x0018u)
#define DAGU_WIFI_MHI_ERDBOFF         ((UINT32)0x0020u)
// The command-ring doorbell. Unlike CHDB/ERDB there is no "CRDBOFF" register to read it from: the
// MHI register map fixes it at 0x70 (upstream drivers/bus/mhi/host/../mhi_regs.h lists
// CRDB at 0x70 after EP 0x74, and the reference's J716fMhiQrtr.h:15-16 spells the same pair as
// CRDB_LO/CRDB_HI). Phase C-1 never rang it; Phase C-2's START_CHAN is the first command this
// driver sends.
#define DAGU_WIFI_MHI_CRDBOFF         ((UINT32)0x0070u)
// Channel context field 0: MHICH_CH_STATE_ENABLED | (burst-disable << 8). The reference writes
// exactly this word for both IPCR channels (J716fWcnProbe.cpp:2622-2624), and the context layout
// below it is the 44-byte record C-1 already leaves zeroed.
#define DAGU_WIFI_MHI_CH_STATE_ENABLED  ((UINT32)0x00000001u)
#define DAGU_WIFI_MHI_CH_DB_BRST_DISABLE ((UINT32)2u)
#define DAGU_WIFI_MHI_CH_CFG_VALUE \
    (DAGU_WIFI_MHI_CH_STATE_ENABLED | (DAGU_WIFI_MHI_CH_DB_BRST_DISABLE << 8))
#define DAGU_WIFI_MHI_CH_TYPE_OUTBOUND ((UINT32)1u)
#define DAGU_WIFI_MHI_CH_TYPE_INBOUND  ((UINT32)2u)
#define DAGU_WIFI_MHI_BHIOFF          ((UINT32)0x0028u)
#define DAGU_WIFI_MHI_BHIEOFF         ((UINT32)0x002Cu)
#define DAGU_WIFI_MHI_CTRL            ((UINT32)0x0038u)
#define DAGU_WIFI_MHI_STATUS          ((UINT32)0x0048u)
#define DAGU_WIFI_MHI_CTRL_RESET      BIT(1)
#define DAGU_WIFI_MHI_STATUS_READY    BIT(0)
#define DAGU_WIFI_MHI_STATUS_SYSERR   BIT(2)
#define DAGU_WIFI_MHI_STATE_SHIFT     8u
#define DAGU_WIFI_MHI_STATE_MASK      ((UINT32)0x0000FF00u)
#define DAGU_WIFI_MHI_CFG_NCH_MASK    ((UINT32)0x000000FFu)
#define DAGU_WIFI_MHI_CFG_NHWCH_SHIFT 8u
#define DAGU_WIFI_MHI_CFG_NHWCH_MASK  ((UINT32)0x0000FF00u)
// NER is a three-bit field (bits 16..18) and NHWER the three above it (19..21); a byte-wide mask
// would let a read-modify-write clobber a field the chip owns (mhi_internal.h MHICFG_*_MASK).
#define DAGU_WIFI_MHI_CFG_NER_SHIFT   16u
#define DAGU_WIFI_MHI_CFG_NER_MASK    ((UINT32)0x00070000u)
#define DAGU_WIFI_MHI_CFG_NHWER_SHIFT 19u
#define DAGU_WIFI_MHI_CFG_NHWER_MASK  ((UINT32)0x00380000u)

#define DAGU_WIFI_BHI_VER_MINOR       ((UINT32)0x0000u)
#define DAGU_WIFI_BHI_VER_MAJOR       ((UINT32)0x0004u)
#define DAGU_WIFI_BHI_EXECENV         ((UINT32)0x0028u)
#define DAGU_WIFI_BHI_STATUS          ((UINT32)0x002Cu)
#define DAGU_WIFI_BHI_ERRCODE         ((UINT32)0x0030u)
// The three words the PBL leaves behind its verdict. `BHI_ERRCODE` alone says *that* the image was
// refused; these say *where* the decode/copy stopped (ath11k reads them back on a failed BHI boot for
// exactly that reason). Read on the error path only -- they are scratch after a success.
#define DAGU_WIFI_BHI_ERRDBG1         ((UINT32)0x0034u)
#define DAGU_WIFI_BHI_ERRDBG2         ((UINT32)0x0038u)
#define DAGU_WIFI_BHI_ERRDBG3         ((UINT32)0x003Cu)
#define DAGU_WIFI_BHI_STATUS_SHIFT    30u
#define DAGU_WIFI_BHI_STATUS_RESET    ((UINT32)0x0u)
#define DAGU_WIFI_BHI_STATUS_SUCCESS  ((UINT32)0x2u)
#define DAGU_WIFI_BHI_STATUS_ERROR    ((UINT32)0x3u)
// Execution environments the BHI block reports (J716fMhiBoot.h:52-61). Phase B requires PBL: if
// the endpoint already reports SBL/AMSS, someone has loaded firmware behind our back and the
// "first MHI read" premise is gone.
#define DAGU_WIFI_BHI_EE_PBL          ((UINT32)0x0u)
#define DAGU_WIFI_BHI_EE_SBL          ((UINT32)0x1u)
#define DAGU_WIFI_BHI_EE_AMSS         ((UINT32)0x2u)
// WFW (4) is the same "firmware is running" state as AMSS, and the reference ends the boot on
// either (J716fMhiBoot.c:132-135); C1-3 and C1-5 both accept it (DaguWifiPhaseC.cpp).
#define DAGU_WIFI_BHI_EE_WFW         ((UINT32)0x4u)

// First-read judgement bounds (phase-b-design.md §7, corrected by the `v67` first read).
//
// REGLEN is the *length of the MHI register block*, not the end of the addressable BAR: the block
// spans [0x00, REGLEN) and everything MHI points at lives *after* it, inside the same BAR0
// aperture. QCA6390 reports REGLEN = 0x100 and BHIOFF = 0x100 -- equal, by construction -- with
// BHIe at 0x224. Reading the bound as "inside REGLEN" therefore rejected the one layout the chip
// actually has: `v67 bstg=8 berr=-31` printed `reglen=0x100 bhioff=0x100 bhieoff=0x224` with
// `bv=0x00000000 ee=0`, because the LAYOUT early-out fired before the BHI block was ever read.
// Both reference implementations bound these offsets by the mapped BAR instead:
//   mhi_pm.c:969-1000       val >= mhi_cntrl->len   (len = pci_resource_len, mhi_qcom.c:127)
//   mhi_init.c:1784         bhie_off >= mhi_cntrl->len
//   J716fWcnProbe.cpp:1529  bhiOff < mapBytes - 0x40
//   J716fMhiBoot.c:16       reglen = io->space ? io->space : rd(REGLEN)  (space overrides REGLEN)
// So: REGLEN must describe a real block inside the aperture we mapped (it is the only thing that
// makes the derived offsets meaningful), and each derived offset is then judged against the mapped
// byte count with room for that sub-block's payload. That is also what keeps the first read from
// walking past a 1 MiB BAR: an offset is only trusted when offset + block <= mapped bytes.
#define DAGU_WIFI_MHI_REGLEN_MIN      ((UINT32)0x00000100u)
#define DAGU_WIFI_MHI_REGLEN_MAX      ((UINT32)0x00200000u)
#define DAGU_WIFI_MHI_OFF_MIN         ((UINT32)0x00000100u)
// 0x40 rather than 0x34 since F3: the diagnostics block ends at BHI_ERRDBG3 (0x3C), and a bound that
// stopped at BHI_ERRCODE would let Phase B accept a layout whose ERRDBG1..3 reads fall outside the
// mapped BAR -- a failure-path read that cannot answer exactly when it is needed.
#define DAGU_WIFI_BHI_BLOCK_BYTES     ((UINT32)0x00000040u)  // BHIOFF .. BHI_ERRDBG3
#define DAGU_WIFI_BHIE_BLOCK_BYTES    ((UINT32)0x0000007Cu)  // BHIEOFF .. BHIe RXVECSTATUS
#define DAGU_WIFI_MHI_ALIGN           ((UINT32)0x4u)
// QCA6390's live values (j716f J716fWcnProbe.cpp:1682). BHI_VER is composed as
// (BHI_VER_MINOR << 16) | BHI_VER_MAJOR, which is the layout j716f reads back as 0x00020001.
#define DAGU_WIFI_BHIEOFF_QCA6390     ((UINT32)0x00000224u)
#define DAGU_WIFI_BHI_VER_QCA6390     ((UINT32)0x00020001u)

// Poll budgets for the two SMMU sync points. Both are direct registers, never the command queue:
// the command queue belongs to the firmware and stalling it would stall UFS translation.
#define DAGU_WIFI_SMMU_TLB_POLLS      100u
#define DAGU_WIFI_SMMU_TLB_POLL_US    10u
#define DAGU_WIFI_SMMU_RB_POLLS       100u
#define DAGU_WIFI_SMMU_RB_POLL_US     10u
// =============================================================================================
// Phase C: the firmware handover (phase-c-design.md §2). Two groups of numbers, both register-level:
// the chip-internal window the QCA6390 needs before its own PBL will accept a download, and the
// BHI/BHIe/MHI-context offsets the download is written through. Nothing here is a policy -- every
// value is either a register address out of ath11k (hw.c / pci.c, quoted in the design doc) or an
// offset out of this chip's own MHI register map.
// ---------------------------------------------------------------------------------------------
// The chip-side register file is 32 MiB wide but only 512 KiB of it is visible through BAR0 at a
// time: 0x310C selects a window (0x40000000 | index) and the data then appears at 0x80000 +
// (offset & 0x7FFFF). Everything below 0x80000 is the *host* register file (MHI/BHI/BHIe) and is
// reachable directly. This split is the whole reason C1-0 exists: without selecting a window the
// writes go to the wrong place and the SBL download fails with a BHI error that reads like SMMU.
#define DAGU_WIFI_QCA_WINDOW_REG      ((UINT32)0x0000310Cu)  // PCIE_PARF_SOC_WINDOWn
#define DAGU_WIFI_QCA_WINDOW_SEL      ((UINT32)0x40000000u)  // "window valid" marker
#define DAGU_WIFI_QCA_WINDOW_DATA     ((UINT32)0x00080000u)  // data aperture base
#define DAGU_WIFI_QCA_WINDOW_SHIFT    19u                    // 512 KiB per window
#define DAGU_WIFI_QCA_WINDOW_INDEX_MASK ((UINT32)0x0000003Fu)
#define DAGU_WIFI_QCA_WINDOW_OFF_MASK ((UINT32)0x0007FFFFu)
#define DAGU_WIFI_QCA_WINDOW_BYTES    ((UINT32)0x00080000u)
#define DAGU_WIFI_QCA_DIRECT_MAX      DAGU_WIFI_QCA_WINDOW_DATA
#define DAGU_WIFI_QCA_WINDOW_COUNT    ((UINT32)0x00000040u)
// The 9 chipPowerUp registers (ath11k hw.c qca6390_regs / pci.c ath11k_pci_sw_reset). Named by what
// the vendor driver calls them, not by address, because the address is the part that changes.
#define DAGU_WIFI_QCA_REG_PCIE_SOC_RESET      ((UINT32)0x1E081B0u)  // write 0x111, read back
#define DAGU_WIFI_QCA_REG_PCIE_SOC_RESET_VAL  ((UINT32)0x00000111u)
#define DAGU_WIFI_QCA_REG_GCC_PCIE_HOT_RST    ((UINT32)0x1E402BCu)
#define DAGU_WIFI_QCA_GCC_PCIE_HOT_RST_BIT    BIT(4)
#define DAGU_WIFI_QCA_REG_PCIE_INT_ALL_CLEAR  ((UINT32)0x1E08228u)
#define DAGU_WIFI_QCA_REG_WLAON_QFPROM_PWR    ((UINT32)0x1F8031Cu)
// C1-0 step 4 drops the fuse block's power gate so the chip can read its own fuses. The vendor
// driver clears *two* bits here, not one: cnss2/pci.c:1349-1357 does
// `WLAON_QFPROM_PWR_CTRL &= ~(BIT(2) | BIT(0))`, and ath11k's qca6390 reset does the same pair.
// Clearing bit 2 alone leaves the second gate asserted: the fuse reads can still answer from what is
// already latched, so a half-powered fuse block does not look like a failure until a later step
// depends on a fuse that was never powered.
#define DAGU_WIFI_QCA_WLAON_QFPROM_PWR_BIT    BIT(2)   // the bit the first transcription cleared
#define DAGU_WIFI_QCA_WLAON_QFPROM_PWR_BIT0   BIT(0)   // the second one cnss2 clears with it
#define DAGU_WIFI_QCA_WLAON_QFPROM_PWR_CLEAR \
    (DAGU_WIFI_QCA_WLAON_QFPROM_PWR_BIT | DAGU_WIFI_QCA_WLAON_QFPROM_PWR_BIT0)
#define DAGU_WIFI_QCA_REG_L1SS_0              ((UINT32)0x1E0C0ACu)  // 0x10, whole word
#define DAGU_WIFI_QCA_REG_L1SS_1              ((UINT32)0x1E0C628u)  // 0x02, byte
#define DAGU_WIFI_QCA_REG_L1SS_2              ((UINT32)0x1E0C62Cu)  // 0x52, byte
#define DAGU_WIFI_QCA_REG_L1SS_3              ((UINT32)0x1E0C634u)  // 0xFF, byte
#define DAGU_WIFI_QCA_L1SS_BYTE_MASK          ((UINT32)0x000000FFu)
#define DAGU_WIFI_QCA_REG_Q6_COOKIE           ((UINT32)0x1F80500u)
#define DAGU_WIFI_QCA_REG_WARM_SW_ENTRY       ((UINT32)0x1F80504u)
#define DAGU_WIFI_QCA_REG_SOC_RESET_CAUSE     ((UINT32)0x1F8060Cu)  // read-clear
#define DAGU_WIFI_QCA_REG_PCIE_SOC_GLOBAL_RST ((UINT32)0x00003008u)
#define DAGU_WIFI_QCA_PCIE_SOC_GLOBAL_RST_BIT BIT(0)
// The four BHIe doorbell/status words step 6 of chipPowerUp clears. Offsets are BHIe-relative and
// identical to the ones C1-4 uses; they are spelled once here so the two steps cannot disagree.
#define DAGU_WIFI_BHIE_TXVECADDR_LO   ((UINT32)0x0000002Cu)
#define DAGU_WIFI_BHIE_TXVECADDR_HI   ((UINT32)0x00000030u)
#define DAGU_WIFI_BHIE_TXVECSIZE      ((UINT32)0x00000034u)
#define DAGU_WIFI_BHIE_TXVECDB        ((UINT32)0x0000003Cu)
#define DAGU_WIFI_BHIE_TXVECSTATUS    ((UINT32)0x00000044u)
#define DAGU_WIFI_BHIE_RXVECDB        ((UINT32)0x00000070u)
#define DAGU_WIFI_BHIE_RXVECSTATUS    ((UINT32)0x00000078u)
// BHI (SBL) doorbell block, BHI-relative. The address/size doorbell is the only way to hand the
// PBL a 512 KiB image, and BHI_STATUS is the only evidence it took it.
#define DAGU_WIFI_BHI_IMGADDR_LO      ((UINT32)0x00000008u)
#define DAGU_WIFI_BHI_IMGADDR_HI      ((UINT32)0x0000000Cu)
#define DAGU_WIFI_BHI_IMGSIZE         ((UINT32)0x00000010u)
#define DAGU_WIFI_BHI_IMGTXDB         ((UINT32)0x00000018u)
#define DAGU_WIFI_BHI_INTVEC          ((UINT32)0x00000020u)
#define DAGU_WIFI_BHI_SEQ_MASK        ((UINT32)0x3FFFFFFFu)  // [29:0] sequence, [31:30] state
// MHI (BAR0-relative) registers C1-3 programs. The context arrays and rings live in host memory;
// these are the pointers the firmware reads back out of its own register file.
#define DAGU_WIFI_MHI_CCABAP         ((UINT32)0x0058u)
#define DAGU_WIFI_MHI_ECABAP         ((UINT32)0x0060u)
#define DAGU_WIFI_MHI_CRCBAP         ((UINT32)0x0068u)
#define DAGU_WIFI_MHI_CTRL_BASE      ((UINT32)0x0080u)
#define DAGU_WIFI_MHI_CTRL_LIMIT     ((UINT32)0x0088u)
#define DAGU_WIFI_MHI_DATA_BASE      ((UINT32)0x0098u)
#define DAGU_WIFI_MHI_DATA_LIMIT     ((UINT32)0x00A0u)
#define DAGU_WIFI_MHI_ERDB            DAGU_WIFI_MHI_ERDBOFF  // live offset, read from the chip
#define DAGU_WIFI_MHI_STATE_M0       ((UINT32)0x2u)
#define DAGU_WIFI_MHI_STATE_BHI      ((UINT32)0x7u)
#define DAGU_WIFI_MHI_STATE_SYSERR   ((UINT32)0xFFu)
// The context-array geometry (mhi_internal.h): 128 channel contexts of 44 bytes, then two event-ring
// contexts, then one command-ring context, then the rings themselves at the next 4 KiB boundary.
#define DAGU_WIFI_MHI_CTX_BYTES      ((UINT32)0x0000002Cu)  // 44: six 32-bit fields + two 64-bit
#define DAGU_WIFI_MHI_CHANNELS       ((UINT32)128u)
#define DAGU_WIFI_MHI_EV_RINGS       ((UINT32)2u)
#define DAGU_WIFI_MHI_CMD_ELEMS      ((UINT32)8u)
#define DAGU_WIFI_MHI_ELEM_BYTES     ((UINT32)0x00000010u)  // one TRE / event element
#define DAGU_WIFI_MHI_ER0_ELEMS      ((UINT32)32u)          // control: MHI_ER (no data)
#define DAGU_WIFI_MHI_ER1_ELEMS      ((UINT32)256u)         // data: IPCR/QRTR/DMA
#define DAGU_WIFI_MHI_ER_TYPE_VALID  ((UINT32)0x00000001u)
#define DAGU_WIFI_MHI_ER_MODERATION_MS ((UINT32)1u)         // ER1 only; ER0 is 0
#define DAGU_WIFI_MHI_CTX_BLOCK_BYTES ((UINT32)0x00008000u) // 32 KiB reserved for the whole block
#define DAGU_WIFI_MHI_CTX_RINGS_OFF  ((UINT32)0x00002000u)   // first 4 KiB boundary after 5764 B
// BHI/BHIe transfer state, in the top two bits of the status registers.
#define DAGU_WIFI_XFER_STATE_SHIFT   30u
#define DAGU_WIFI_XFER_PENDING       0u
#define DAGU_WIFI_XFER_SUCCESS       2u
#define DAGU_WIFI_XFER_ERROR         3u
#define DAGU_WIFI_XFER_LINK_DOWN     0xFFFFFFFFu  // a full-ones read is "nothing answered yet"
// Sequence numbers. 0x5EED/0x5EEE are j716f's measured values (porting.toml:552), so our log lines
// can be compared against that run field by field instead of by shape.
#define DAGU_WIFI_C_SEQ_FIRST        ((UINT32)0x00005EEDu)
#define DAGU_WIFI_C_SBL_BYTES        DAGU_WIFI_ARENA_SEG_BYTES  // 512 KiB: one BHI image
#define DAGU_WIFI_C_BHIE_SEGS_MAX    9u   // ceil(4,352,144 / 512 KiB); the arena has 16 units
#define DAGU_WIFI_C_POLL_MS          5u   // one tick, the vendor's IOSleep(5) loop
// 2000 x 5 ms = 10 s *per wait*, not for the whole phase. That is the reference's own allowance:
// its MHI boot loop runs 3000 iterations of IOSleep(5) and gives each phase 2000 of them before
// j716f_mhi_boot_timeout() (J716fWcnProbe.cpp:1966-1970). One 5 s shared by the chip's own reset,
// the SBL, the contexts and the AMSS boot would report a slow-but-healthy AMSS boot as a link
// fault, so each waiting step resets the counter (DaguWifiPhaseC.cpp, `stepTicks`).
#define DAGU_WIFI_C_TICKS            2000u
// How often (in ticks) a full-ones read means "the endpoint reset its own PCIe core" and the run
// re-arms BAR0/COMMAND instead of counting it as a failure. The reference uses the same 40 x 5 ms
// cadence in its boot loop (J716fWcnProbe.cpp:1966).
#define DAGU_WIFI_C_REFRESH_TICKS    40u
#define DAGU_WIFI_C_ROM_POLLS        5u   // chipPowerUp step 1: 5 writes, 5 ms apart
#define DAGU_WIFI_C_ROM_SLEEP_MS     5u
#define DAGU_WIFI_C_ROM_SETTLE_MS    10u
#define DAGU_WIFI_C_L1SS_TRIES       10u
#define DAGU_WIFI_C_L1SS_SLEEP_MS    2u

#endif /* DAGU_WIFI_BOARD_H */

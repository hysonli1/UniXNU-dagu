// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2Regs.h - SM8250-AC ("kona", VPU_VERSION_IRIS2) video subsystem register map.
 *
 * Every value below is copied from the Xiaomi kona kernel tree, not guessed.  The
 * "source:" tag on each item names the file and line the number came from, so the
 * next reader can re-verify it:
 *
 *   vidc/hfi_iris2.c   refs/dagu/Xiaomi_Kernel_OpenSource/techpack/video/msm/vidc/hfi_iris2.c
 *   vidc/hfi_common.c  .../techpack/video/msm/vidc/hfi_common.c
 *   dts/kona-vidc.dtsi refs/dagu/kernel_devicetree/qcom/kona-vidc.dtsi
 *   dts/kona.dtsi      refs/dagu/kernel_devicetree/qcom/kona.dtsi
 *   clk/videocc-kona.c refs/dagu/Xiaomi_Kernel_OpenSource/drivers/clk/qcom/videocc-kona.c
 *
 * All "offset" constants are relative to the vidc register base (kVenusBase) unless
 * the name says otherwise; Absolute() turns one into a physical address.
 *
 * Note on the brief's "VCODEC_SS_*" names: the IRIS2 block in this kernel revision has
 * no register named VCODEC_SS_*.  What exists at the sub-system level is the
 * VCODEC_NOC_ERL_MAIN_* error-log block at +0x00010000 (hfi_iris2.c:149-171) and the
 * AON MVP NOC low-power handshake at +0x000E0000 (hfi_iris2.c:146-147).  Those are
 * what this header exposes; nothing was invented to match the brief's template names.
 *
 * Header is freestanding C++17: types.h (package/Common) only, no static constructors.
 */
#ifndef UNIXNU_VIDEO_IRIS2REGS_H
#define UNIXNU_VIDEO_IRIS2REGS_H

#include "types.h"

namespace iris2 {
namespace regs {

// ---------------------------------------------------------------------------
// Top level: the vidc device node.
// ---------------------------------------------------------------------------

// source: dts/kona-vidc.dtsi:7  reg = <0x0aa00000 0x00100000>
constexpr UINT64 kVenusBase = 0x0AA00000ull;
// source: dts/kona-vidc.dtsi:7
constexpr UINT32 kVenusSize = 0x00100000u;
// source: dts/kona-vidc.dtsi:8  interrupts = <GIC_SPI 174 IRQ_TYPE_LEVEL_HIGH>
constexpr UINT32 kIrqSpiId = 174u;

// source: dts/kona.dtsi:2487-2497  qcom,videocc@abf0000, reg = <0xabf0000 0x10000>
constexpr UINT64 kVideoCcBase = 0x0ABF0000ull;
constexpr UINT32 kVideoCcSize = 0x00010000u;

// ---------------------------------------------------------------------------
// Address block bases, relative to kVenusBase.
// ---------------------------------------------------------------------------

// source: hfi_iris2.c:9
constexpr UINT32 kVbifBaseOffs = 0x00080000u;
// source: hfi_iris2.c:11
constexpr UINT32 kCpuBaseOffs = 0x000A0000u;
// source: hfi_iris2.c:13  CPU_CS_BASE_OFFS_IRIS2 = CPU_BASE_OFFS_IRIS2 (no +0x12000 step,
// that step is the older IRIS1/common layout in hfi_io_common.h:14)
constexpr UINT32 kCpuCsBaseOffs = kCpuBaseOffs;
// source: hfi_iris2.c:14
constexpr UINT32 kCpuIcBaseOffs = kCpuBaseOffs;
// source: hfi_iris2.c:12
constexpr UINT32 kAonBaseOffs = 0x000E0000u;
// source: hfi_iris2.c:93
constexpr UINT32 kWrapperBaseOffs = 0x000B0000u;
// source: hfi_iris2.c:110  WRAPPER_TZ_BASE_OFFS (file-local, not exported as *_IRIS2)
constexpr UINT32 kWrapperTzBaseOffs = 0x000C0000u;
// source: hfi_iris2.c:152  VCODEC_NOC_VIDEO_A_NOC_BASE_OFFS
constexpr UINT32 kVcodecNocBaseOffs = 0x00010000u;

constexpr UINT64 Absolute(UINT32 offset) { return kVenusBase + offset; }

// ---------------------------------------------------------------------------
// CPU_CS block: HFI control, queues, UC region.  All "+0x1C..+0x168" offsets are
// from hfi_iris2.c:16-84; the comments name the IRIS2 alias and the HFI meaning.
// ---------------------------------------------------------------------------

// source: hfi_iris2.c:16  CPU_CS_A2HSOFTINTCLR_IRIS2
constexpr UINT32 kCpuCsA2hSoftIntClr = kCpuCsBaseOffs + 0x1Cu;
// source: hfi_iris2.c:17  CPU_CS_VCICMD_IRIS2
constexpr UINT32 kCpuCsVciCmd = kCpuCsBaseOffs + 0x20u;
// source: hfi_iris2.c:18-21  CPU_CS_VCICMDARG0..3_IRIS2
constexpr UINT32 kCpuCsVciCmdArg0 = kCpuCsBaseOffs + 0x24u;
constexpr UINT32 kCpuCsVciCmdArg1 = kCpuCsBaseOffs + 0x28u;
constexpr UINT32 kCpuCsVciCmdArg2 = kCpuCsBaseOffs + 0x2Cu;
constexpr UINT32 kCpuCsVciCmdArg3 = kCpuCsBaseOffs + 0x30u;
// source: hfi_iris2.c:22  HFI_DSP_QTBL_ADDR (hfi_io_common.h:113)
constexpr UINT32 kCpuCsVimiMsg = kCpuCsBaseOffs + 0x34u;
// source: hfi_iris2.c:23  HFI_DSP_UC_REGION_ADDR (hfi_io_common.h:124)
constexpr UINT32 kCpuCsVimiMsgAg0 = kCpuCsBaseOffs + 0x38u;
// source: hfi_iris2.c:24  HFI_DSP_UC_REGION_SIZE (hfi_io_common.h:132)
constexpr UINT32 kCpuCsVimiMsgAg1 = kCpuCsBaseOffs + 0x3Cu;
// source: hfi_iris2.c:25  CTRL_INIT_IRIS2 / CPU_CS_SCIACMD_IRIS2
constexpr UINT32 kCtrlInit = kCpuCsBaseOffs + 0x48u;
// source: hfi_iris2.c:28  CTRL_STATUS_IRIS2 / CPU_CS_SCIACMDARG0_IRIS2
constexpr UINT32 kCtrlStatus = kCpuCsBaseOffs + 0x4Cu;
// source: hfi_iris2.c:34  QTBL_INFO_IRIS2
constexpr UINT32 kQtblInfo = kCpuCsBaseOffs + 0x50u;
// source: hfi_iris2.c:36  QTBL_ADDR_IRIS2
constexpr UINT32 kQtblAddr = kCpuCsBaseOffs + 0x54u;
// source: hfi_iris2.c:38  VERSION_INFO_IRIS2
constexpr UINT32 kVersionInfo = kCpuCsBaseOffs + 0x58u;
// source: hfi_iris2.c:40  SFR_ADDR_IRIS2
constexpr UINT32 kSfrAddr = kCpuCsBaseOffs + 0x5Cu;
// source: hfi_iris2.c:42  MMAP_ADDR_IRIS2 (QDSS map)
constexpr UINT32 kMmapAddr = kCpuCsBaseOffs + 0x60u;
// source: hfi_iris2.c:44  UC_REGION_ADDR_IRIS2
constexpr UINT32 kUcRegionAddr = kCpuCsBaseOffs + 0x64u;
// source: hfi_iris2.c:46  UC_REGION_SIZE_IRIS2
constexpr UINT32 kUcRegionSize = kCpuCsBaseOffs + 0x68u;
// source: hfi_iris2.c:70  CPU_CS_H2XSOFTINTEN_IRIS2
constexpr UINT32 kCpuCsH2xSoftIntEn = kCpuCsBaseOffs + 0x148u;
// source: hfi_iris2.c:82  CPU_IC_SOFTINT_IRIS2 (host -> firmware doorbell)
constexpr UINT32 kCpuIcSoftInt = kCpuIcBaseOffs + 0x150u;
// source: hfi_iris2.c:73  CPU_CS_X2RPMh_IRIS2 (FAL10 feature control, HPG 6.1.2 step 1)
constexpr UINT32 kCpuCsX2Rpmh = kCpuCsBaseOffs + 0x168u;

// ---------------------------------------------------------------------------
// CPU_CS field values.
// ---------------------------------------------------------------------------

// source: hfi_iris2.c:29  CPU_CS_SCIACMDARG0_HFI_CTRL_ERROR_STATUS_BMSK_IRIS2
constexpr UINT32 kCtrlErrorStatusMask = 0x000000FEu;
// source: hfi_iris2.c:30  CPU_CS_SCIACMDARG0_HFI_CTRL_PC_READY_IRIS2
constexpr UINT32 kCtrlPcReady = 0x00000100u;
// source: hfi_iris2.c:31  CPU_CS_SCIACMDARG0_HFI_CTRL_INIT_IDLE_MSG_BMSK_IRIS2
constexpr UINT32 kCtrlInitIdleMsg = 0x40000000u;
// source: hfi_iris2.c:361-363  ctrl_init_val = BIT(0); | BIT(1) when cvp_internal
constexpr UINT32 kCtrlInitBoot = 0x00000001u;
constexpr UINT32 kCtrlInitCvp = 0x00000002u;
// source: hfi_iris2.c:367-370  boot loop: (ctrl_status & kCtrlErrorStatusMask) == 0x4
// means "invalid setting for UC_REGION"
constexpr UINT32 kCtrlErrorUcRegionInvalid = 0x4u;

// source: hfi_iris2.c:75-80  CPU_CS_X2RPMh_* field layout
constexpr UINT32 kX2RpmhMask0 = 0x1u;
constexpr UINT32 kX2RpmhMask0Shift = 0u;
constexpr UINT32 kX2RpmhMask1 = 0x2u;
constexpr UINT32 kX2RpmhMask1Shift = 1u;
constexpr UINT32 kX2RpmhSwOverride = 0x4u;
constexpr UINT32 kX2RpmhSwOverrideShift = 0x3u;
// source: hfi_iris2.c:174  HPG 6.1.2 step 1 writes 0x3 (both masks set)
constexpr UINT32 kX2RpmhPowerOff = 0x3u;
// source: hfi_iris2.c:389  CPU_CS_X2RPMh is cleared after boot
constexpr UINT32 kX2RpmhBootClear = 0x0u;
// source: hfi_iris2.c:386  CPU_CS_H2XSOFTINTEN = 0x1 before the first command
constexpr UINT32 kH2xSoftIntEnEnable = 0x1u;

// source: hfi_iris2.c:83  CPU_IC_SOFTINT_H2A_SHFT_IRIS2 (0, unlike the common
// hfi_io_common.h:76 value 0xF)
constexpr UINT32 kSoftIntH2aShift = 0u;
// source: hfi_iris2.c:391  __raise_interrupt_iris2 writes 1 << kSoftIntH2aShift
constexpr UINT32 kSoftIntH2aValue = 1u;
// source: hfi_iris2.c:342  CPU_CS_A2HSOFTINTCLR is written with 1 to ack
constexpr UINT32 kA2hSoftIntClrAck = 0x1u;

// source: hfi_iris2.c:170  __setup_ucregion_memory_map_iris2 writes QTBL_INFO = 0x01
constexpr UINT32 kQtblInfoEnabled = 0x01u;

// ---------------------------------------------------------------------------
// Wrapper block: interrupt status / mask / low-power handshake.
// ---------------------------------------------------------------------------

// source: hfi_iris2.c:94  WRAPPER_INTR_STATUS_IRIS2
constexpr UINT32 kWrapperIntrStatus = kWrapperBaseOffs + 0x0Cu;
// source: hfi_iris2.c:95  WRAPPER_INTR_STATUS_A2HWD_BMSK_IRIS2 (watchdog)
constexpr UINT32 kIntrStatusA2hWd = 0x8u;
// source: hfi_iris2.c:96  WRAPPER_INTR_STATUS_A2H_BMSK_IRIS2
constexpr UINT32 kIntrStatusA2h = 0x4u;
// source: hfi_iris2.c:98  WRAPPER_INTR_MASK_IRIS2
constexpr UINT32 kWrapperIntrMask = kWrapperBaseOffs + 0x10u;
// source: hfi_iris2.c:99  WRAPPER_INTR_MASK_A2HWD_BMSK_IRIS2
constexpr UINT32 kIntrMaskA2hWd = 0x8u;
// source: hfi_iris2.c:100  WRAPPER_INTR_MASK_A2HCPU_BMSK_IRIS2
constexpr UINT32 kIntrMaskA2hCpu = 0x4u;
// source: hfi_iris2.c:111-113  __interrupt_init_iris2 comment: reset value 0x1F6
constexpr UINT32 kIntrMaskResetValue = 0x1F6u;
// source: hfi_iris2.c:115-119  unmask = mask & ~(A2HWD | A2HCPU)
constexpr UINT32 kIntrMaskUnmaskedHostBits = kIntrMaskA2hWd | kIntrMaskA2hCpu;

// source: hfi_iris2.c:106-107  debug bridge LPI handshake (HPG 6.1.2 steps 3 & 4)
constexpr UINT32 kWrapperDebugBridgeLpiControl = kWrapperBaseOffs + 0x54u;
constexpr UINT32 kWrapperDebugBridgeLpiStatus = kWrapperBaseOffs + 0x58u;
constexpr UINT32 kDebugBridgeLpiSet = 0x7u;
constexpr UINT32 kDebugBridgeLpiClear = 0x0u;
constexpr UINT32 kDebugBridgeLpiMask = 0x7u;

// source: hfi_iris2.c:102-104
constexpr UINT32 kWrapperCpuClockConfig = kWrapperBaseOffs + 0x2000u;
constexpr UINT32 kWrapperCpuCgcDis = kWrapperBaseOffs + 0x2010u;
constexpr UINT32 kWrapperCpuStatus = kWrapperBaseOffs + 0x2014u;
// source: dts/kona-vidc.dtsi:41  qcom,reg-presets = <0xB0088 0x0>
// Written with 0 during power collapse; the vendor tree does not name the field.
constexpr UINT32 kRegPresetAhb2Axi = 0x000B0088u;

// ---------------------------------------------------------------------------
// Trust-zone wrapper (read-only status from the non-secure world).
// ---------------------------------------------------------------------------

// source: hfi_iris2.c:111-113
constexpr UINT32 kWrapperTzCpuClockConfig = kWrapperTzBaseOffs + 0x0u;
constexpr UINT32 kWrapperTzCpuStatus = kWrapperTzBaseOffs + 0x10u;
// source: hfi_iris2.c:288-291  wfi_status = BIT(0) & WRAPPER_TZ_CPU_STATUS
constexpr UINT32 kTzCpuStatusWfi = 0x1u;

// ---------------------------------------------------------------------------
// AON MVP NOC low-power handshake.
// ---------------------------------------------------------------------------

// source: hfi_iris2.c:146-147
constexpr UINT32 kAonWrapperMvpNocLpiControl = kAonBaseOffs + 0x0u;
constexpr UINT32 kAonWrapperMvpNocLpiStatus = kAonBaseOffs + 0x4u;
// source: hfi_iris2.c:180-186  control = 0x1, then poll status bit0
constexpr UINT32 kAonMvpNocLpiRequest = 0x1u;
constexpr UINT32 kAonMvpNocLpiAck = 0x1u;

// ---------------------------------------------------------------------------
// VCODEC NOC error-log block (sub-system level).  hfi_iris2.c:152-171.  Reading
// these is diagnostic only; the driver does it from __noc_error_info_iris2().
// ---------------------------------------------------------------------------

// source: hfi_iris2.c:153
constexpr UINT32 kNocErlMainSwidLow = 0x00011200u;
// source: hfi_iris2.c:154
constexpr UINT32 kNocErlMainSwidHigh = 0x00011204u;
// source: hfi_iris2.c:155
constexpr UINT32 kNocErlMainMainCtlLow = 0x00011208u;
// source: hfi_iris2.c:156
constexpr UINT32 kNocErlMainErrVldLow = 0x00011210u;
// source: hfi_iris2.c:157
constexpr UINT32 kNocErlMainErrClrLow = 0x00011218u;
// source: hfi_iris2.c:158-171
constexpr UINT32 kNocErlMainErrLog0Low = 0x00011220u;
constexpr UINT32 kNocErlMainErrLog0High = 0x00011224u;
constexpr UINT32 kNocErlMainErrLog1Low = 0x00011228u;
constexpr UINT32 kNocErlMainErrLog1High = 0x0001122Cu;
constexpr UINT32 kNocErlMainErrLog2Low = 0x00011230u;
constexpr UINT32 kNocErlMainErrLog2High = 0x00011234u;
constexpr UINT32 kNocErlMainErrLog3Low = 0x00011238u;
constexpr UINT32 kNocErlMainErrLog3High = 0x0001123Cu;

// ---------------------------------------------------------------------------
// videocc@abf0000 (0xABF0000, 64 KiB): the video clock controller that has to be
// running before the first CPU_CS write.  Offsets are inside kVideoCcBase.
// source: drivers/clk/qcom/videocc-kona.c
// ---------------------------------------------------------------------------

// source: videocc-kona.c:137 (.offset of video_pll0, CLK_ALPHA_PLL_TYPE_LUCID)
constexpr UINT32 kVideoPll0 = 0x042Cu;
// source: videocc-kona.c:~196 (.offset of video_pll1, LUCID)
constexpr UINT32 kVideoPll1 = 0x07D0u;

// source: videocc-kona.c:285 (.cmd_rcgr of video_cc_mvs0_clk_src)
constexpr UINT32 kMvs0CmdRcgr = 0x0B94u;
// source: videocc-kona.c:324
constexpr UINT32 kMvs1CmdRcgr = 0x0BB4u;
// source: videocc-kona.c:260
constexpr UINT32 kAhbCmdRcgr = 0x0BD4u;
// source: videocc-kona.c:372
constexpr UINT32 kXoCmdRcgr = 0x0ECCu;
// source: videocc-kona.c:353
constexpr UINT32 kSleepCmdRcgr = 0x0EF0u;

// source: videocc-kona.c:203  video_cc_mvs0_div_clk_src .reg
constexpr UINT32 kMvs0Div = 0x0D54u;
// source: videocc-kona.c:216  video_cc_mvs0c_div2_div_clk_src .reg
constexpr UINT32 kMvs0cDiv2 = 0x0C54u;
// source: videocc-kona.c:229  video_cc_mvs1_div_clk_src .reg
constexpr UINT32 kMvs1Div = 0x0DD4u;
// source: videocc-kona.c:242  video_cc_mvs1c_div2_div_clk_src .reg
constexpr UINT32 kMvs1cDiv2 = 0x0CF4u;

// Branch enable registers; the enable bit is BIT(0) in each (enable_mask = BIT(0)).
// source: videocc-kona.c:406,424,442,460,478,496,514
constexpr UINT32 kMvs0ClkEn = 0x0D34u;
constexpr UINT32 kMvs0cClkEn = 0x0C34u;
constexpr UINT32 kMvs1ClkEn = 0x0DB4u;
constexpr UINT32 kMvs1cClkEn = 0x0CD4u;
constexpr UINT32 kMvs1Div2ClkEn = 0x0DF4u;
constexpr UINT32 kAhbClkEn = 0x0E58u;
constexpr UINT32 kXoClkEn = 0x0EECu;
constexpr UINT32 kSleepClkEn = 0x0F10u;
// source: videocc-kona.c:388-391  clk_branch2 enable_mask
constexpr UINT32 kBranchEnableBit = 0x1u;

// source: videocc-kona.c:569  .max_register = 0xf4c
constexpr UINT32 kVideoCcMaxRegister = 0x0F4Cu;

// source: dts/kona-vidc.dtsi:22-25  iris-ctl-supply = mvs0c_gdsc,
// vcodec-supply = mvs0_gdsc: the two power domains the register block needs.
// source: dts/kona-vidc.dtsi:28-31  clocks = gcc_video_axi0, VIDEO_CC_MVS0C_CLK
// (core_clk), VIDEO_CC_MVS0_CLK (vcodec_clk)
constexpr UINT32 kClockCore = kMvs0cClkEn;
constexpr UINT32 kClockVcodec = kMvs0ClkEn;

}  // namespace regs
}  // namespace iris2

#endif  // UNIXNU_VIDEO_IRIS2REGS_H

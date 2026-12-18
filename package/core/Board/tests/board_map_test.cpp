/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host verification suite for package/core/Board/ (Wave 4 W4-1 Part A):
 *
 *   1. Exact compile-time (`static_assert`) and runtime numerical agreement between the 5
 *      authoritative board maps (DaguPinMap.h, DaguBusMap.h, DaguSmmuMap.h, DaguPasMap.h,
 *      DaguPowerMap.h) and every host-safe live driver header in package/.
 *   2. Exhaustive pairwise conflict & invariant checks across the entire board:
 *        - Main TLMM pins (40 pins): zero duplicate (tile, gpio) and zero duplicate global gpio
 *        - LPASS LPI TLMM pins (3 active SWR pins): zero collisions, OE==FALSE, disjoint from DMIC
 *        - Active QUPv3 SEs (8 SEs): zero overlapping MMIO windows, unique GCC vote bits & SPIs
 *        - I2C slave devices (8 devices): valid 7-bit addresses, zero duplicate (seBase, addr7)
 *        - Apps SMMU streams (23 entries): zero ((a.sid ^ b.sid) & ~(a.mask | b.mask)) overlaps,
 *          all 17 firmware-protected SIDs covered, ADSP mask==0, UFS 0x00E0 bypass, PCIe0 0x1C01
 *          translate, DPU/Venus ACTLR==0x103, SLPI FastRPC 0x0541/0x0542/0x0543 bypass with
 *          mask==0 and neither protectedStream nor immutable; GPU SMMU (4 entries) separate at
 *          0x03DA0000
 *        - PAS regions (3 loaders): unique PAS IDs, disjoint carveouts below Bank 1 DRAM,
 *          bit-for-bit policy match with package/soc/Qcom/scm/QcomPas.cpp
 *        - SPMI peripherals (9 entries): valid PPID formula/range, zero duplicates
 *        - RPMh rails (18 entries): valid <=8-byte names, unique (client, rail), disjoint VRM rails
 *        - Reserved memory (9 regions): 4 KiB-aligned, strictly sorted, disjoint, < 0xC0000000
 *
 * Compiled under -std=c++20 -Wall -Wextra -Werror -fno-exceptions -fno-rtti -fsanitize=address,undefined.
 */
#include <stdio.h>
#include <string.h>

/* ---- The 5 authoritative board truth-table headers under test ---- */
#include "core/Board/DaguPinMap.h"
#include "core/Board/DaguBusMap.h"
#include "core/Board/DaguSmmuMap.h"
#include "core/Board/DaguPasMap.h"
#include "core/Board/DaguPowerMap.h"

/* ---- Live host-safe driver core headers cross-checked for exact agreement ---- */
#include "drivers/Touch/DaguTouchBoard.h"
#include "drivers/Sensors/qcom/hall/DaguHallCore.h"
#include "drivers/Wifi/DaguWifiBoard.h"
#include "drivers/Audio/board/DaguAudioBoard.h"
#include "drivers/Audio/dsp/DaguRpmhVote.h"
#include "drivers/Audio/amp/DaguAudioAmpProbe.h"
#include "drivers/Audio/dsp/DaguSwrWcd.h"
#include "drivers/Video/core/Iris2Smmu.h"
#ifndef DAGU_VIDEO_HOST_TEST
#define DAGU_VIDEO_HOST_TEST 1
#endif
#include "drivers/Video/core/Iris2Pas.h"
#include "drivers/Video/core/Iris2Power.h"
#include "drivers/Adreno650/include/A650SmmuRegs.h"
#include "drivers/Buttons/DaguButtonsCore.h"
#include "drivers/Power/rtc/DaguRtcCore.h"
#include "drivers/Power/charging/DaguChargingCore.h"
#include "drivers/Performance/epss/DaguEpssCore.h"
#include "drivers/Power/battery/pmic/DaguPmicPowerCore.h"

/* DaguUsbHw.h defines legacy DAGU_GCC_BASE/SIZE and DAGU_CMD_DB_SIZE that collide with
 * DaguAudioBoard.h (DAGU_CMD_DB_SIZE) and DaguBtCore.h (DAGU_GCC_BASE/SIZE). Capture
 * DaguAudioBoard.h's value first, include DaguUsbHw.h, capture its constants, then cleanly
 * undefine the three legacy macros before including DaguBtCore.h. Neither existing driver header
 * is modified in Part A. */
namespace {
constexpr UINT32 kAudioCmdDbSize = DAGU_CMD_DB_SIZE;
}
#undef DAGU_CMD_DB_SIZE
#include "soc/Qcom/smmu/QcomAppsSmmu.h"
#include "drivers/Usb/DaguUsbHw.h"
namespace {
constexpr UINT16 kUsb0SmmuSid = DAGU_USB0_SMMU_SID;
constexpr UINT16 kUsbPonPpid = DAGU_PM8150_PON_PPID;
constexpr UINT64 kUsbImemBase = DAGU_IMEM_BASE;
constexpr UINT64 kUsbImemSize = DAGU_IMEM_SIZE;
constexpr UINT32 kUsbImemReasonOff = DAGU_IMEM_RESTART_REASON_OFF;
constexpr UINT32 kUsbLdoMode = DAGU_USB_LDO_MODE;
constexpr UINT64 kUsbCmdDbBase = DAGU_CMD_DB_BASE;
constexpr UINT64 kUsbCmdDbSize = DAGU_CMD_DB_SIZE;
constexpr UINT64 kUsbRscDrvBase = DAGU_RSC_DRV_BASE;
constexpr UINT64 kUsbRscDrvSize = DAGU_RSC_DRV_SIZE;
} /* namespace */
#undef DAGU_GCC_BASE
#undef DAGU_GCC_SIZE
#include "drivers/Bluetooth/DaguBtCore.h"

/* ============================================================================================
 * Compile-Time Exact Numerical Identity Gates (static_assert)
 * ============================================================================================ */

/* ---- 1. Pin Map vs Live Driver Core Headers ---- */
static_assert(DAGU_BOARD_PIN_TOUCH_SPI_TILE == DAGU_TOUCH_SPI_TILE, "Touch SPI tile mismatch");
static_assert(DAGU_BOARD_PIN_TOUCH_SPI_MISO_GPIO == DAGU_TOUCH_SPI_GPIO_FIRST + DAGU_TOUCH_SPI_MISO,
              "Touch MISO GPIO mismatch");
static_assert(DAGU_BOARD_PIN_TOUCH_SPI_MOSI_GPIO == DAGU_TOUCH_SPI_GPIO_FIRST + DAGU_TOUCH_SPI_MOSI,
              "Touch MOSI GPIO mismatch");
static_assert(DAGU_BOARD_PIN_TOUCH_SPI_CLK_GPIO == DAGU_TOUCH_SPI_GPIO_FIRST + DAGU_TOUCH_SPI_CLK,
              "Touch CLK GPIO mismatch");
static_assert(DAGU_BOARD_PIN_TOUCH_SPI_CS_GPIO ==
                  DAGU_TOUCH_SPI_GPIO_FIRST + DAGU_TOUCH_SPI_CS_GPIO,
              "Touch CS GPIO mismatch");
static_assert(DAGU_BOARD_PIN_TOUCH_SPI_FUNC == DAGU_TOUCH_QUP4_FUNC, "Touch QUP4 func mismatch");
static_assert(DAGU_BOARD_PIN_TOUCH_IRQ_TILE == DAGU_TOUCH_IRQ_TILE, "Touch IRQ tile mismatch");
static_assert(DAGU_BOARD_PIN_TOUCH_IRQ_GPIO == DAGU_TOUCH_IRQ_GPIO, "Touch IRQ GPIO mismatch");
static_assert(DAGU_BOARD_PIN_TOUCH_RST_TILE == DAGU_TOUCH_RST_TILE, "Touch RST tile mismatch");
static_assert(DAGU_BOARD_PIN_TOUCH_RST_GPIO == DAGU_TOUCH_RST_GPIO, "Touch RST GPIO mismatch");
static_assert(DAGU_BOARD_PIN_TOUCH_RST_PULL == DAGU_TOUCH_PULL_UP && DAGU_TOUCH_PULL_UP == 3u,
              "Touch RST PULL_UP must be 3u (bug D6-2 guard)");

static_assert(DAGU_BOARD_PIN_HALL_LID_GPIO == DAGU_HALL_LID_GPIO, "Hall lid GPIO mismatch");
static_assert(DAGU_BOARD_PIN_HALL_TABLET_GPIO == DAGU_HALL_TABLET_GPIO,
              "Hall tablet GPIO mismatch");

static_assert(DAGU_BOARD_PIN_BT_TILE == DAGU_TLMM_NORTH, "BT TLMM tile mismatch");
static_assert(DAGU_BOARD_PIN_BT_UART_CTS_GPIO == DAGU_BT_GPIO_UART_CTS, "BT CTS GPIO mismatch");
static_assert(DAGU_BOARD_PIN_BT_UART_RTS_GPIO == DAGU_BT_GPIO_UART_RTS, "BT RTS GPIO mismatch");
static_assert(DAGU_BOARD_PIN_BT_UART_TX_GPIO == DAGU_BT_GPIO_UART_TX, "BT TX GPIO mismatch");
static_assert(DAGU_BOARD_PIN_BT_UART_RX_GPIO == DAGU_BT_GPIO_UART_RX, "BT RX GPIO mismatch");
static_assert(DAGU_BOARD_PIN_BT_UART_FUNC == DAGU_BT_PIN_FUNC_QUP6, "BT QUP6 func mismatch");
static_assert(DAGU_BOARD_PIN_BT_RESET_GPIO == DAGU_BT_GPIO_RESET, "BT reset GPIO mismatch");
static_assert(DAGU_BOARD_PIN_BT_SW_CTRL_GPIO == DAGU_BT_GPIO_SW_CTRL, "BT sw_ctrl GPIO mismatch");

static_assert(DAGU_BOARD_PIN_WIFI_TILE == DAGU_WIFI_TLMM_NORTH, "Wi-Fi TLMM tile mismatch");
static_assert(DAGU_BOARD_PIN_WIFI_WLAN_EN_GPIO == DAGU_WIFI_GPIO_WLAN_EN,
              "Wi-Fi WLAN_EN GPIO mismatch");
static_assert(DAGU_BOARD_PIN_WIFI_PERST_GPIO == DAGU_WIFI_GPIO_PCIE0_PERST,
              "Wi-Fi PERST GPIO mismatch");
static_assert(DAGU_BOARD_PIN_WIFI_CLKREQ_GPIO == DAGU_WIFI_GPIO_PCIE0_CLKREQ,
              "Wi-Fi CLKREQ GPIO mismatch");
static_assert(DAGU_BOARD_PIN_WIFI_WAKE_GPIO == DAGU_WIFI_GPIO_PCIE0_WAKE,
              "Wi-Fi WAKE GPIO mismatch");

static_assert(DAGU_BOARD_LPI_TLMM_BASE == DAGU_LPASS_LPI_TLMM_BASE, "LPI TLMM base mismatch");
static_assert(DAGU_BOARD_LPI_TLMM_SIZE == DAGU_LPASS_LPI_TLMM_SIZE, "LPI TLMM size mismatch");
static_assert(DAGU_BOARD_LPI_TLMM_STRIDE == DAGU_LPASS_LPI_STRIDE, "LPI TLMM stride mismatch");
static_assert(DAGU_BOARD_LPI_PIN_DMIC01_CLK == DAGU_LPI_GPIO_DMIC01_CLK, "DMIC01 CLK mismatch");
static_assert(DAGU_BOARD_LPI_PIN_DMIC01_DATA == DAGU_LPI_GPIO_DMIC01_DATA, "DMIC01 DATA mismatch");
static_assert(DAGU_BOARD_LPI_PIN_DMIC23_CLK == DAGU_LPI_GPIO_DMIC23_CLK, "DMIC23 CLK mismatch");
static_assert(DAGU_BOARD_LPI_PIN_DMIC23_DATA == DAGU_LPI_GPIO_DMIC23_DATA, "DMIC23 DATA mismatch");

/* ---- 2. Bus Map vs Live Driver Core Headers ---- */
static_assert(DAGU_BOARD_BUS_TOUCH_SE_BASE == DAGU_TOUCH_SE_BASE, "Touch SE4 base mismatch");
static_assert(DAGU_BOARD_BUS_QUP_SE_SIZE == DAGU_TOUCH_SE_SIZE, "Touch SE size mismatch");
static_assert(DAGU_BOARD_BUS_QUP_WRAP0_BASE == DAGU_TOUCH_QUP_BASE, "Wrap0 base mismatch");
static_assert(DAGU_BOARD_BUS_QUP_WRAP_SIZE == DAGU_TOUCH_QUP_SIZE, "Wrap0 size mismatch");
static_assert(DAGU_BOARD_BUS_VOTE_TOUCH == DAGU_TOUCH_GCC_VOTE, "Touch GCC vote mismatch");
static_assert(kDaguTouchSpiConfig.maxHz == DAGU_TOUCH_SPI_MAX_HZ, "Touch SPI Hz mismatch");
static_assert(kDaguTouchSpiConfig.mode == DAGU_TOUCH_SPI_MODE, "Touch SPI mode mismatch");
static_assert(kDaguTouchSpiConfig.cpol == DAGU_TOUCH_SPI_CPOL, "Touch SPI CPOL mismatch");
static_assert(kDaguTouchSpiConfig.cpha == DAGU_TOUCH_SPI_CPHA, "Touch SPI CPHA mismatch");
static_assert(kDaguTouchSpiConfig.chipSelect == DAGU_TOUCH_SPI_CS, "Touch SPI CS mismatch");
static_assert(kDaguTouchSpiConfig.bitsPerWord == DAGU_TOUCH_SPI_BPW, "Touch SPI BPW mismatch");

static_assert(DAGU_BOARD_BUS_BT_SE_BASE == DAGU_BT_SE6_BASE_PHYS, "BT SE6 base mismatch");
static_assert(DAGU_BOARD_BUS_QUP_SE_SIZE == DAGU_BT_SE6_WINDOW_BYTES, "BT SE6 size mismatch");
static_assert(DAGU_BOARD_BUS_VOTE_BT == DAGU_BT_GCC_WRAP0_BT_VOTE, "BT GCC vote mismatch");
static_assert(kDaguBtUartConfig.gccRcgCmdReg == DAGU_BT_GCC_RCG_SE6, "BT RCG reg mismatch");
static_assert(kDaguBtUartConfig.gccHaltReg == DAGU_BT_GCC_SE6_HALT_REG, "BT halt reg mismatch");
static_assert(kDaguBtUartConfig.oversampling == DAGU_BT_UART_OVERSAMPLING,
              "BT oversampling mismatch");
static_assert(kDaguBtUartConfig.initRcgHz == DAGU_BT_RCG_TARGET_HZ, "BT init RCG Hz mismatch");

/* Combined subsystem GCC 0x52008 vote masks matching driver static_asserts bit-for-bit. */
static_assert(DAGU_BOARD_BUS_VOTE_BACKLIGHT == 0x02BC0000u,
              "Backlight GCC vote must match DualKtz8866.cpp (0x02BC0000)");
static_assert(DAGU_BOARD_BUS_VOTE_FUEL_GAUGE == 0x083C07C0u,
              "FuelGauge GCC vote must match DaguFuelGauge.cpp (0x083C07C0)");
static_assert(DAGU_BOARD_BUS_VOTE_AUDIO_AMP == 0x00002BC0u,
              "Audio amp GCC vote must match DaguAudioAmpProbe.cpp (0x00002BC0)");
static_assert(DAGU_BOARD_BUS_VOTE_PCIE0 == DAGU_WIFI_GCC_PCIE0_VOTE_MASK,
              "PCIe0 GCC vote mismatch");

static_assert(DAGU_BOARD_PCIE0_PARF_BASE == DAGU_WIFI_PARF_BASE, "PCIe0 PARF base mismatch");
static_assert(DAGU_BOARD_PCIE0_PARF_SIZE == DAGU_WIFI_PARF_SIZE, "PCIe0 PARF size mismatch");
static_assert(DAGU_BOARD_PCIE0_PHY_BASE == DAGU_WIFI_PHY_BASE, "PCIe0 PHY base mismatch");
static_assert(DAGU_BOARD_PCIE0_DBI_BASE == DAGU_WIFI_DBI_BASE, "PCIe0 DBI base mismatch");
static_assert(DAGU_BOARD_PCIE0_ELBI_BASE == DAGU_WIFI_ELBI_BASE, "PCIe0 ELBI base mismatch");
static_assert(DAGU_BOARD_PCIE0_ATU_BASE == DAGU_WIFI_ATU_BASE, "PCIe0 ATU base mismatch");
static_assert(DAGU_BOARD_PCIE0_CFG_BASE == DAGU_WIFI_CFG_BASE, "PCIe0 CFG base mismatch");
static_assert(DAGU_BOARD_PCIE0_MEM_BASE == DAGU_WIFI_MEM_BASE, "PCIe0 MEM base mismatch");
static_assert(DAGU_BOARD_PCIE0_GDSCR == DAGU_WIFI_GDSC_GCC_OFFSET, "PCIe0 GDSC offset mismatch");

static_assert(DAGU_BOARD_SWR2_MCLK_HZ == DAGU_SWR_MCLK_HZ, "SoundWire MCLK mismatch");
static_assert(DAGU_BOARD_LPASS_TX_MACRO_BASE == DAGU_LPASS_TX_MACRO_BASE, "TX macro base mismatch");
static_assert(DAGU_BOARD_LPASS_VA_MACRO_BASE == DAGU_LPASS_VA_MACRO_BASE, "VA macro base mismatch");

/* ---- 3. SMMU Map vs Single-Authority QcomAppsSmmu & Consumer Headers ---- */
static_assert(DAGU_BOARD_APPS_SMMU_BASE == dagu_qcom::kAppsSmmuBase,
              "Apps SMMU base vs QcomAppsSmmu mismatch");
static_assert(DAGU_BOARD_APPS_SMMU_MAPPED_SIZE == dagu_qcom::kAppsSmmuSize,
              "Apps SMMU mapped window vs QcomAppsSmmu mismatch");
static_assert(DAGU_BOARD_APPS_SMMU_MAPPED_SIZE <= DAGU_BOARD_APPS_SMMU_SIZE,
              "Apps SMMU mapped window must fit inside DT reg span");
static_assert(DAGU_BOARD_APPS_SMMU_BASE == dagu_video::Iris2Smmu::kSmmuBase,
              "Apps SMMU base vs Iris2Smmu mismatch");
static_assert(DAGU_BOARD_APPS_SMMU_MAPPED_SIZE == dagu_video::Iris2Smmu::kSmmuSize,
              "Apps SMMU mapped size vs Iris2Smmu mismatch");

static_assert(DAGU_BOARD_SMMU_SID_USB0 == kUsb0SmmuSid, "USB0 SID mismatch");
static_assert(DAGU_BOARD_SMMU_SID_ADSP == DAGU_ADSP_SMMU_SID, "ADSP SID mismatch");
static_assert(DAGU_BOARD_SMMU_MASK_ADSP == 0u,
              "ADSP SMR mask MUST be 0 per SM8250 TZ virtualised apps_smmu rule");
static_assert(DAGU_BOARD_SMMU_ADSP_DT_LEGACY_MASK == DAGU_ADSP_SMMU_SID_MASK,
              "ADSP legacy DT mask reference mismatch");
static_assert(DAGU_BOARD_SMMU_SID_PCIE0_EP == DAGU_WIFI_EP_SID, "PCIe0 EP SID mismatch");
static_assert(DAGU_BOARD_SMMU_SID_PCIE0_BASE == DAGU_WIFI_SMMU_SID_BASE, "PCIe0 SID base mismatch");
static_assert(DAGU_BOARD_SMMU_SID_VENUS_NS == dagu_video::Iris2Smmu::kSidVenusNs,
              "Venus NS SID mismatch");
static_assert(DAGU_BOARD_SMMU_MASK_VENUS_NS == dagu_video::Iris2Smmu::kSidMask,
              "Venus NS mask mismatch");
static_assert(DAGU_BOARD_APPS_SMMU_ACTLR_DPU_VENUS == dagu_video::Iris2Smmu::kActlrVenus,
              "ACTLR 0x103 mismatch vs Iris2Smmu");
static_assert(DAGU_BOARD_SMMU_VENUS_NS_IOVA_BASE == dagu_video::Iris2Smmu::kIovaBase,
              "Venus IOVA base mismatch");
static_assert(DAGU_BOARD_SMMU_VENUS_NS_IOVA_LIMIT == dagu_video::Iris2Smmu::kIovaLimit,
              "Venus IOVA limit mismatch");
static_assert(DAGU_BOARD_GPU_SMMU_CB_GPU == dagu_gpu::kSmmuCbGpu, "GPU SMMU CB0 mismatch");
static_assert(DAGU_BOARD_GPU_SMMU_CB_GMU == dagu_gpu::kSmmuCbGmu, "GPU SMMU CB1 mismatch");
static_assert(DAGU_BOARD_GPU_SMMU_BASE != DAGU_BOARD_APPS_SMMU_BASE,
              "GPU SMMU must be separate from Apps SMMU");

/* ---- 4. PAS Map vs Live Driver Core Headers ---- */
static_assert(DAGU_BOARD_PAS_ADSP_ID == DAGU_ADSP_PAS_ID, "ADSP PAS ID mismatch");
static_assert(DAGU_BOARD_PAS_ADSP_SSCTL == DAGU_ADSP_SSCTL, "ADSP SSCTL mismatch");
static_assert(DAGU_BOARD_PAS_ADSP_REMOTE_PID == DAGU_ADSP_REMOTE_PID, "ADSP remote PID mismatch");
static_assert(DAGU_BOARD_PAS_ADSP_CARVEOUT_PHYS == DAGU_ADSP_CARVEOUT_PHYS,
              "ADSP carveout phys mismatch");
static_assert(DAGU_BOARD_PAS_ADSP_CARVEOUT_SIZE == DAGU_ADSP_CARVEOUT_SIZE,
              "ADSP carveout size mismatch");
static_assert(DAGU_BOARD_PAS_VENUS_ID == dagu_video::Iris2Pas::kPasIdVenus, "Venus PAS ID mismatch");
static_assert(DAGU_BOARD_PAS_VENUS_CARVEOUT_PHYS == dagu_video::Iris2Pas::kCarveoutPa,
              "Venus carveout phys mismatch");
static_assert(DAGU_BOARD_PAS_VENUS_CARVEOUT_SIZE == dagu_video::Iris2Pas::kCarveoutSize,
              "Venus carveout size mismatch");
static_assert(DAGU_BOARD_PAS_VENUS_TAIL_META == dagu_video::Iris2Pas::kMetaReserve,
              "Venus tail meta reserve mismatch");

/* ---- 5. Power Map vs Live Driver Core Headers ---- */
static_assert(DAGU_BOARD_SPMI_PPID_PM8150_PON == DAGU_PMIC_PON_PPID,
              "PON PPID vs DaguButtonsCore mismatch");
static_assert(DAGU_BOARD_SPMI_PPID_PM8150_PON == kUsbPonPpid, "PON PPID vs DaguUsbHw mismatch");
static_assert(DAGU_BOARD_SPMI_PPID_PM8150_GPIO6 == DAGU_PMIC_GPIO6_PPID,
              "GPIO6 PPID vs DaguButtonsCore mismatch");
static_assert(DAGU_BOARD_SPMI_PPID_PM8150_RTC == DAGU_RTC_PPID, "RTC PPID mismatch");
static_assert(DAGU_BOARD_SPMI_PPID_PM8150_RTC_ALM == DAGU_RTC_ALARM_PPID, "RTC alarm PPID mismatch");
static_assert(DAGU_BOARD_SPMI_PPID_PM8150_SDAM == DAGU_RTC_SDAM_PPID, "SDAM PPID mismatch");
static_assert(DAGU_BOARD_PMIC_SID_PM8150B == DAGU_SMB5_SID, "PM8150B SID mismatch");
static_assert(DAGU_BOARD_SPMI_PPID_SMB5_CHGR == DAGU_SMB5_CHGR_PPID, "SMB5 CHGR PPID mismatch");
static_assert(DAGU_BOARD_SPMI_PPID_SMB5_DCDC == DAGU_SMB5_DCDC_PPID, "SMB5 DCDC PPID mismatch");
static_assert(DAGU_BOARD_SPMI_PPID_SMB5_USBIN == DAGU_SMB5_USBIN_PPID, "SMB5 USBIN PPID mismatch");
static_assert(DAGU_BOARD_SPMI_PPID_SMB5_TYPEC == DAGU_SMB5_TYPEC_PPID, "SMB5 TYPEC PPID mismatch");

static_assert(DAGU_BOARD_POWER_CMD_DB_PHYS == DAGU_CMD_DB_PHYS &&
                  DAGU_BOARD_POWER_CMD_DB_PHYS == kUsbCmdDbBase,
              "cmd-db phys mismatch");
static_assert(DAGU_BOARD_POWER_CMD_DB_SIZE == kAudioCmdDbSize &&
                  DAGU_BOARD_POWER_CMD_DB_SIZE == kUsbCmdDbSize,
              "cmd-db size mismatch");
static_assert(DAGU_BOARD_POWER_RSC_DRV2_PHYS == DAGU_RSC_DRV2_PHYS &&
                  DAGU_BOARD_POWER_RSC_DRV2_PHYS == kUsbRscDrvBase,
              "RSC DRV-2 phys mismatch");
static_assert(DAGU_BOARD_POWER_RSC_DRV2_SIZE == DAGU_RSC_DRV2_SIZE &&
                  DAGU_BOARD_POWER_RSC_DRV2_SIZE == kUsbRscDrvSize,
              "RSC DRV-2 size mismatch");
static_assert(DAGU_BOARD_POWER_AOSS_QMP_PHYS == DAGU_AOSS_QMP_PHYS, "AOSS QMP phys mismatch");
static_assert(DAGU_BOARD_POWER_AOSS_QMP_SIZE == DAGU_AOSS_QMP_SIZE, "AOSS QMP size mismatch");
static_assert(DAGU_BOARD_POWER_SMEM_PHYS == DAGU_SMEM_PHYS, "SMEM phys mismatch");
static_assert(DAGU_BOARD_POWER_SMEM_SIZE == DAGU_SMEM_SIZE, "SMEM size mismatch");
static_assert(DAGU_BOARD_POWER_EPSS_BASE_0 == DAGU_EPSS_BASE_PHYS_0, "EPSS base0 mismatch");
static_assert(DAGU_BOARD_POWER_EPSS_STRIDE == DAGU_EPSS_DOMAIN_STRIDE, "EPSS stride mismatch");
static_assert(DAGU_BOARD_POWER_EPSS_DOMAINS == DAGU_EPSS_DOMAIN_COUNT, "EPSS domains mismatch");
static_assert(DAGU_BOARD_POWER_IMEM_BASE == kUsbImemBase, "IMEM base mismatch");
static_assert(DAGU_BOARD_POWER_IMEM_SIZE == kUsbImemSize, "IMEM size mismatch");
static_assert(DAGU_BOARD_POWER_IMEM_REASON_OFF == kUsbImemReasonOff, "IMEM reason off mismatch");
static_assert(DAGU_BOARD_POWER_VRM_MODE_HPM == DAGU_BT_VRM_MODE_HPM &&
                  DAGU_BOARD_POWER_VRM_MODE_HPM == kUsbLdoMode,
              "RPMh VRM HPM mode mismatch");

/* ============================================================================================
 * Minimal Assertion Harness (matches qcom/pinctrl & qcom/clk output format)
 * ============================================================================================ */

namespace {

UINT32 gChecks = 0u;
UINT32 gFailures = 0u;

void Check(bool ok, const CHAR8 *msg)
{
    gChecks++;
    if (!ok) {
        gFailures++;
        fprintf(stderr, "FAIL: %s\n", msg);
    }
}

void CheckU32(UINT32 got, UINT32 want, const CHAR8 *msg)
{
    gChecks++;
    if (got != want) {
        gFailures++;
        fprintf(stderr, "FAIL: %s (got=0x%x want=0x%x)\n", msg, (unsigned)got, (unsigned)want);
    }
}

void CheckU64(UINT64 got, UINT64 want, const CHAR8 *msg)
{
    gChecks++;
    if (got != want) {
        gFailures++;
        fprintf(stderr, "FAIL: %s (got=0x%llx want=0x%llx)\n", msg, (unsigned long long)got,
                (unsigned long long)want);
    }
}

void CheckStr(const CHAR8 *got, const CHAR8 *want, const CHAR8 *msg)
{
    gChecks++;
    if (!got || !want || strcmp(got, want) != 0) {
        gFailures++;
        fprintf(stderr, "FAIL: %s (got=\"%s\" want=\"%s\")\n", msg, got ? got : "<null>",
                want ? want : "<null>");
    }
}

bool RangesOverlap(UINT64 baseA, UINT64 sizeA, UINT64 baseB, UINT64 sizeB)
{
    if (sizeA == 0u || sizeB == 0u) return false;
    const UINT64 endA = baseA + sizeA;
    const UINT64 endB = baseB + sizeB;
    return (baseA < endB) && (baseB < endA);
}

const DaguBoardPin *FindPinByName(const CHAR8 *name)
{
    for (UINT32 i = 0u; i < ARRAY_SIZE(kDaguBoardPins); ++i) {
        if (strcmp(kDaguBoardPins[i].name, name) == 0) return &kDaguBoardPins[i];
    }
    return nullptr;
}

const DaguBoardSmmuStream *FindAppsSmmuByName(const CHAR8 *name)
{
    for (UINT32 i = 0u; i < ARRAY_SIZE(kDaguAppsSmmuStreams); ++i) {
        if (strcmp(kDaguAppsSmmuStreams[i].name, name) == 0) return &kDaguAppsSmmuStreams[i];
    }
    return nullptr;
}

const DaguBoardSpmiPeripheral *FindSpmiByPpid(UINT16 ppid)
{
    for (UINT32 i = 0u; i < ARRAY_SIZE(kDaguSpmiPeripherals); ++i) {
        if (kDaguSpmiPeripherals[i].ppid == ppid) return &kDaguSpmiPeripherals[i];
    }
    return nullptr;
}

const DaguBoardRpmhRail *FindRpmhRail(DaguBoardRpmhClient client, const CHAR8 *name)
{
    for (UINT32 i = 0u; i < ARRAY_SIZE(kDaguRpmhRails); ++i) {
        if (kDaguRpmhRails[i].client == client &&
            strcmp(kDaguRpmhRails[i].resourceName, name) == 0) {
            return &kDaguRpmhRails[i];
        }
    }
    return nullptr;
}

const DaguBoardReservedMem *FindReservedMem(const CHAR8 *name)
{
    for (UINT32 i = 0u; i < ARRAY_SIZE(kDaguReservedMemory); ++i) {
        if (strcmp(kDaguReservedMemory[i].name, name) == 0) return &kDaguReservedMemory[i];
    }
    return nullptr;
}

/* ============================================================================================
 * Suite 1: DaguPinMap.h
 * ============================================================================================ */
void TestPinMap()
{
    const UINT32 n = (UINT32)ARRAY_SIZE(kDaguBoardPins);
    CheckU32(n, DAGU_BOARD_PIN_COUNT, "kDaguBoardPins count matches DAGU_BOARD_PIN_COUNT (40)");

    /* Per-entry validity checks. */
    for (UINT32 i = 0u; i < n; ++i) {
        const DaguBoardPin &p = kDaguBoardPins[i];
        Check(p.name != nullptr && p.name[0] != '\0', "pin has non-empty name");
        Check(p.subsystem != nullptr && p.subsystem[0] != '\0', "pin has non-empty subsystem");
        Check(qcomTlmmTileValid(p.tile) != FALSE, "pin tile is WEST/SOUTH/NORTH");
        Check(p.gpio < DAGU_BOARD_PIN_TLMM_GPIO_COUNT, "pin gpio < 180 (SM8250 kona range)");
        Check(p.func <= QCOM_TLMM_FUNC_MAX, "pin func <= 15");
        Check(p.pull <= QCOM_TLMM_PULL_UP, "pin pull in 0..3");
        Check(p.drive <= QCOM_TLMM_DRV_CODE_MAX, "pin drive in 0..7");
        CheckU64(daguBoardPinPhys(&p), qcomTlmmPinBase(p.tile, p.gpio),
                 "daguBoardPinPhys agrees with qcomTlmmPinBase");
    }

    /* Exhaustive pairwise collision checks: zero duplicate (tile, gpio), global gpio, phys, name. */
    UINT32 pairsChecked = 0u;
    bool dupTileGpio = false;
    bool dupGlobalGpio = false;
    bool dupPhys = false;
    bool dupName = false;
    for (UINT32 i = 0u; i < n; ++i) {
        for (UINT32 j = i + 1u; j < n; ++j) {
            pairsChecked++;
            if (kDaguBoardPins[i].tile == kDaguBoardPins[j].tile &&
                kDaguBoardPins[i].gpio == kDaguBoardPins[j].gpio) {
                dupTileGpio = true;
            }
            if (kDaguBoardPins[i].gpio == kDaguBoardPins[j].gpio) {
                dupGlobalGpio = true;
            }
            if (daguBoardPinPhys(&kDaguBoardPins[i]) == daguBoardPinPhys(&kDaguBoardPins[j])) {
                dupPhys = true;
            }
            if (strcmp(kDaguBoardPins[i].name, kDaguBoardPins[j].name) == 0) {
                dupName = true;
            }
        }
    }
    CheckU32(pairsChecked, (n * (n - 1u)) / 2u, "all main TLMM pin pairs checked");
    Check(!dupTileGpio, "ZERO duplicate (tile, gpio) collisions across board");
    Check(!dupGlobalGpio, "ZERO duplicate global GPIO numbers across board");
    Check(!dupPhys, "ZERO duplicate TLMM physical pad addresses across board");
    Check(!dupName, "ZERO duplicate pin names across board");

    /* Cross-check Wi-Fi kDaguWifiPins[] exact ctl words & GPIO numbers. */
    const CHAR8 *const kWifiBoardNames[DAGU_WIFI_PIN_COUNT] = {
        "wifi_pcie0_perst", "wifi_pcie0_clkreq", "wifi_pcie0_wake", "wifi_wlan_en"
    };
    for (UINT32 i = 0u; i < DAGU_WIFI_PIN_COUNT; ++i) {
        const DaguBoardPin *bp = FindPinByName(kWifiBoardNames[i]);
        Check(bp != nullptr, "Wi-Fi pin present in kDaguBoardPins");
        if (bp != nullptr) {
            CheckU32(bp->tile, DAGU_WIFI_TLMM_NORTH, "Wi-Fi pin on NORTH tile");
            CheckU32(bp->gpio, kDaguWifiPins[i].gpio, "Wi-Fi pin GPIO agrees with DaguWifiBoard.h");
            CheckU32(daguBoardPinCtl(bp), kDaguWifiPins[i].ctl,
                     "Wi-Fi pin encoded ctl agrees with kDaguWifiPins[i].ctl");
        }
    }

    /* Cross-check Bluetooth 6 pins exact ctl words & physical addresses vs DaguBtCore.h. */
    const struct {
        const CHAR8 *name;
        UINT32 gpio;
        UINT32 ctl;
        UINT64 phys;
    } kBtExpected[6] = {
        { "bt_uart_cts", DAGU_BT_GPIO_UART_CTS, daguBtPinCfgUartCts(), DAGU_BT_TLMM_GPIO16_PHYS },
        { "bt_uart_rts", DAGU_BT_GPIO_UART_RTS, daguBtPinCfgUartRts(), DAGU_BT_TLMM_GPIO17_PHYS },
        { "bt_uart_tx", DAGU_BT_GPIO_UART_TX, daguBtPinCfgUartTx(), DAGU_BT_TLMM_GPIO18_PHYS },
        { "bt_uart_rx", DAGU_BT_GPIO_UART_RX, daguBtPinCfgUartRx(), DAGU_BT_TLMM_GPIO19_PHYS },
        { "bt_reset", DAGU_BT_GPIO_RESET, daguBtPinCfgReset(), DAGU_BT_TLMM_GPIO21_PHYS },
        { "bt_sw_ctrl", DAGU_BT_GPIO_SW_CTRL, daguBtPinCfgSwCtrl(), DAGU_BT_TLMM_GPIO124_PHYS },
    };
    for (UINT32 i = 0u; i < 6u; ++i) {
        const DaguBoardPin *bp = FindPinByName(kBtExpected[i].name);
        Check(bp != nullptr, "BT pin present in kDaguBoardPins");
        if (bp != nullptr) {
            CheckU32(bp->gpio, kBtExpected[i].gpio, "BT pin GPIO matches DaguBtCore.h");
            CheckU32(daguBoardPinCtl(bp), kBtExpected[i].ctl, "BT pin ctl matches DaguBtCore.h");
            CheckU64(daguBoardPinPhys(bp), kBtExpected[i].phys, "BT pin phys matches DaguBtCore.h");
        }
    }

    /* Cross-check Backlight HWEN (R2 red line), Touch RST (D6-2 PULL_UP==3), Hall OE==FALSE,
     * Audio TDM DATA1 func==3, Audio WCD938x reset ctl==0x03C0. */
    const DaguBoardPin *blHwen = FindPinByName("bl_hwen");
    Check(blHwen != nullptr && blHwen->tile == QCOM_TLMM_WEST && blHwen->gpio == 139u &&
              blHwen->func == 0u && blHwen->pull == QCOM_TLMM_PULL_NONE &&
              blHwen->drive == QCOM_TLMM_DRV_6MA && blHwen->isOutput != FALSE,
          "Backlight HWEN WEST GPIO 139 6mA output matches DualKtz8866.cpp");

    const DaguBoardPin *touchRst = FindPinByName("touch_rst");
    Check(touchRst != nullptr && touchRst->pull == QCOM_TLMM_PULL_UP &&
              touchRst->pull != QCOM_TLMM_PULL_KEEPER && touchRst->pull == 3u,
          "Touch RST GPIO 100 uses PULL_UP=3u (not 2u keeper, D6-2)");

    const DaguBoardPin *hallLid = FindPinByName("hall_lid");
    const DaguBoardPin *hallTab = FindPinByName("hall_tablet");
    Check(hallLid != nullptr && hallLid->gpio == DAGU_HALL_LID_GPIO &&
              hallLid->tile == QCOM_TLMM_NORTH && hallLid->pull == QCOM_TLMM_PULL_UP &&
              hallLid->isOutput == FALSE,
          "Hall lid NORTH GPIO 110 input+PULL_UP matches DaguHall");
    Check(hallTab != nullptr && hallTab->gpio == DAGU_HALL_TABLET_GPIO &&
              hallTab->tile == QCOM_TLMM_NORTH && hallTab->pull == QCOM_TLMM_PULL_UP &&
              hallTab->isOutput == FALSE,
          "Hall tablet NORTH GPIO 121 input+PULL_UP matches DaguHall");

    const DaguBoardPin *tdmData1 = FindPinByName("audio_tdm_data1");
    Check(tdmData1 != nullptr && tdmData1->tile == QCOM_TLMM_WEST && tdmData1->gpio == 137u &&
              tdmData1->func == 3u && tdmData1->drive == QCOM_TLMM_DRV_8MA &&
              tdmData1->isOutput != FALSE,
          "Audio TDM DATA1 WEST GPIO 137 is func 3 (not 1), 8mA, output");

    const DaguBoardPin *wcdRst = FindPinByName("audio_wcd_rst");
    Check(wcdRst != nullptr && wcdRst->tile == QCOM_TLMM_SOUTH && wcdRst->gpio == 32u,
          "Audio WCD938x reset is SOUTH GPIO 32");
    if (wcdRst != nullptr) {
        CheckU32(daguBoardPinCtl(wcdRst), 0x03C0u, "WCD938x reset ctl == 0x03C0 (DaguSwrWcd.cpp)");
        CheckU64(daguBoardPinPhys(wcdRst), 0x0F520000ULL,
                 "WCD938x reset phys == 0x0F520000 (DaguSwrWcd.cpp)");
    }

    /* Separate LPASS LPI TLMM pin checks (3 active TX SoundWire pads). */
    const UINT32 nlpi = (UINT32)ARRAY_SIZE(kDaguLpiPins);
    CheckU32(nlpi, DAGU_BOARD_LPI_PIN_COUNT, "kDaguLpiPins count == 3");
    for (UINT32 i = 0u; i < nlpi; ++i) {
        const DaguBoardLpiPin &lp = kDaguLpiPins[i];
        Check(lp.lpiGpio < DAGU_BOARD_LPI_TLMM_GPIO_COUNT, "LPI gpio < 14");
        Check(lp.isOutput == FALSE, "LPI SoundWire OE MUST stay FALSE");
        CheckU32(lp.ctlWord, qcomTlmmEncodeCtl(lp.func, lp.pull, lp.drive, lp.isOutput),
                 "LPI SoundWire ctlWord matches encoded fields");
        Check(lp.lpiGpio != DAGU_LPI_GPIO_DMIC01_CLK && lp.lpiGpio != DAGU_LPI_GPIO_DMIC01_DATA &&
                  lp.lpiGpio != DAGU_LPI_GPIO_DMIC23_CLK && lp.lpiGpio != DAGU_LPI_GPIO_DMIC23_DATA,
              "LPI SoundWire pad disjoint from Bolero DMIC pads 6..9");
        for (UINT32 j = i + 1u; j < nlpi; ++j) {
            Check(lp.lpiGpio != kDaguLpiPins[j].lpiGpio, "unique LPI gpio");
            Check((lp.slewBit & kDaguLpiPins[j].slewBit) == 0u, "disjoint LPI slew bits");
        }
    }
}

/* ============================================================================================
 * Suite 2: DaguBusMap.h
 * ============================================================================================ */
void TestBusMap()
{
    const UINT32 nSe = (UINT32)ARRAY_SIZE(kDaguBoardQupSe);
    CheckU32(nSe, DAGU_BOARD_QUP_SE_COUNT, "kDaguBoardQupSe count == 8 active SEs");
    Check(nSe >= 7u, "at least 7 active QUP SEs on dagu");

    for (UINT32 i = 0u; i < nSe; ++i) {
        const DaguBoardQupSe &se = kDaguBoardQupSe[i];
        Check(se.name != nullptr && se.name[0] != '\0', "SE has name");
        Check(se.owner != nullptr && se.owner[0] != '\0', "SE has owner");
        Check(se.wrapper <= 1u, "SE wrapper in {0, 1}");
        Check(se.seIndex < DAGU_BOARD_BUS_QUP_SE_PER_WRAP, "SE index < 8");
        CheckU32(se.globalSe, se.wrapper * DAGU_BOARD_BUS_QUP_SE_PER_WRAP + se.seIndex,
                 "SE globalSe == wrapper*8 + seIndex");
        CheckU32(se.size, DAGU_BOARD_BUS_QUP_SE_SIZE, "SE window size == 0x4000");
        Check((se.base & (DAGU_BOARD_BUS_QUP_SE_SIZE - 1u)) == 0u, "SE base 16 KiB aligned");
        const UINT64 expectedBase =
            ((se.wrapper == 0u) ? DAGU_BOARD_BUS_QUP_WRAP0_SE0_BASE
                                : DAGU_BOARD_BUS_QUP_WRAP1_SE0_BASE) +
            (UINT64)se.seIndex * DAGU_BOARD_BUS_QUP_SE_STRIDE;
        CheckU64(se.base, expectedBase, "SE base == wrapSe0Base + seIndex * 0x4000");
        const UINT64 expectedWrap =
            (se.wrapper == 0u) ? DAGU_BOARD_BUS_QUP_WRAP0_BASE : DAGU_BOARD_BUS_QUP_WRAP1_BASE;
        CheckU64(se.wrapperBase, expectedWrap, "SE wrapperBase matches wrapper");
        CheckU32(se.gccVoteReg, QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE,
                 "SE GCC vote register == 0x52008");
        Check(se.gccSeVote != 0u && (se.gccSeVote & (se.gccSeVote - 1u)) == 0u,
              "SE GCC vote bit is single-bit power of 2");
        Check((se.gccSeVote & se.gccFabricVote) == 0u,
              "SE GCC vote bit disjoint from fabric vote mask");
        Check(se.busHz > 0u, "SE busHz > 0");
    }

    /* Exhaustive pairwise conflict checks across all 8 QUPv3 SEs. */
    bool seOverlap = false;
    bool seDupGlobal = false;
    bool seDupVoteBit = false;
    bool seDupSpi = false;
    bool seDupName = false;
    for (UINT32 i = 0u; i < nSe; ++i) {
        for (UINT32 j = i + 1u; j < nSe; ++j) {
            if (RangesOverlap(kDaguBoardQupSe[i].base, kDaguBoardQupSe[i].size,
                              kDaguBoardQupSe[j].base, kDaguBoardQupSe[j].size)) {
                seOverlap = true;
            }
            if (kDaguBoardQupSe[i].globalSe == kDaguBoardQupSe[j].globalSe) seDupGlobal = true;
            if ((kDaguBoardQupSe[i].gccSeVote & kDaguBoardQupSe[j].gccSeVote) != 0u) {
                seDupVoteBit = true;
            }
            if (kDaguBoardQupSe[i].gicSpi == kDaguBoardQupSe[j].gicSpi) seDupSpi = true;
            if (strcmp(kDaguBoardQupSe[i].name, kDaguBoardQupSe[j].name) == 0) seDupName = true;
        }
    }
    Check(!seOverlap, "ZERO overlapping QUP SE MMIO windows");
    Check(!seDupGlobal, "ZERO duplicate QUP global SE indices");
    Check(!seDupVoteBit, "ZERO duplicate QUP GCC 0x52008 SE vote bits");
    Check(!seDupSpi, "ZERO duplicate QUP GIC SPI numbers");
    Check(!seDupName, "ZERO duplicate QUP SE names");

    /* Verify Bluetooth UART is confirmed live silicon Wrap0 SE6 (0x00998000). */
    bool foundBtSe6 = false;
    for (UINT32 i = 0u; i < nSe; ++i) {
        if (strcmp(kDaguBoardQupSe[i].owner, "bluetooth") == 0) {
            foundBtSe6 = true;
            CheckU64(kDaguBoardQupSe[i].base, 0x00998000ULL, "BT UART is Wrap0 SE6 0x00998000");
            CheckU32((UINT32)kDaguBoardQupSe[i].protocol, (UINT32)DAGU_BOARD_BUS_PROTO_UART,
                     "BT SE6 protocol is UART");
            CheckU32(kDaguBoardQupSe[i].gicSpi, 607u, "BT SE6 GIC SPI == 607");
        }
    }
    Check(foundBtSe6, "Bluetooth SE6 entry present in kDaguBoardQupSe");
    CheckU32(kDaguBtUartConfig.initRcgHz / (kDaguBtUartConfig.initBaud * kDaguBtUartConfig.oversampling),
             kDaguBtUartConfig.initSerDiv, "BT UART divider 7372800 / (115200 * 16) == 4");

    /* I2C slave device checks (8 devices across 6 I2C SEs). */
    const UINT32 nDev = (UINT32)ARRAY_SIZE(kDaguBoardI2cDevices);
    CheckU32(nDev, DAGU_BOARD_I2C_DEVICE_COUNT, "kDaguBoardI2cDevices count == 8");
    UINT32 audioAmpCount = 0u;
    for (UINT32 i = 0u; i < nDev; ++i) {
        const DaguBoardI2cDevice &dev = kDaguBoardI2cDevices[i];
        Check(dev.addr7 >= 0x08u && dev.addr7 <= 0x77u, "I2C 7-bit address in valid 0x08..0x77");
        bool seMatch = false;
        for (UINT32 s = 0u; s < nSe; ++s) {
            if (kDaguBoardQupSe[s].base == dev.seBase) {
                seMatch = true;
                CheckU32((UINT32)kDaguBoardQupSe[s].protocol, (UINT32)DAGU_BOARD_BUS_PROTO_I2C,
                         "I2C device points to an I2C SE");
                CheckU32(kDaguBoardQupSe[s].globalSe, dev.globalSe,
                         "I2C device globalSe agrees with kDaguBoardQupSe");
            }
        }
        Check(seMatch, "I2C device seBase exists in kDaguBoardQupSe");
        if (strcmp(dev.subsystem, "audio-amp") == 0) audioAmpCount++;
        for (UINT32 j = i + 1u; j < nDev; ++j) {
            Check(!(dev.seBase == kDaguBoardI2cDevices[j].seBase &&
                    dev.addr7 == kDaguBoardI2cDevices[j].addr7),
                  "ZERO duplicate (seBase, addr7) I2C slave collisions");
        }
    }
    CheckU32(audioAmpCount, DAGU_AUDIO_AMP_COUNT, "4x CS35L41 amps in kDaguBoardI2cDevices");

    /* PCIe0 non-overlapping regions (ELBI 0xF20..0xFC8 lies after DBI dm_core 0x000..0xF1D). */
    Check(0x0F1Du <= (DAGU_BOARD_PCIE0_ELBI_BASE - DAGU_BOARD_PCIE0_DBI_BASE),
          "PCIe0 ELBI starts after DBI dm_core 0xF1D");
    Check(!RangesOverlap(DAGU_BOARD_PCIE0_PARF_BASE, DAGU_BOARD_PCIE0_PARF_SIZE,
                         DAGU_BOARD_PCIE0_PHY_BASE, DAGU_BOARD_PCIE0_PHY_SIZE),
          "PCIe0 PARF and PHY windows disjoint");
    Check(!RangesOverlap(DAGU_BOARD_PCIE0_DBI_BASE, DAGU_BOARD_PCIE0_DBI_SIZE,
                         DAGU_BOARD_PCIE0_ATU_BASE, DAGU_BOARD_PCIE0_ATU_SIZE),
          "PCIe0 DBI and ATU windows disjoint");
    Check(!RangesOverlap(DAGU_BOARD_PCIE0_CFG_BASE, DAGU_BOARD_PCIE0_CFG_SIZE,
                         DAGU_BOARD_PCIE0_MEM_BASE, DAGU_BOARD_PCIE0_MEM_SIZE),
          "PCIe0 CFG and MEM windows disjoint");
}

/* ============================================================================================
 * Suite 3: DaguSmmuMap.h
 * ============================================================================================ */
void TestSmmuMap()
{
    /* Self-test the overlap predicate on known overlapping & disjoint pairs first! */
    Check(daguBoardSmmuStreamsOverlap(0x0820u, 0x0402u, 0x0822u, 0x0000u) != FALSE,
          "overlap predicate detects DPU unsec covering 0x0822");
    Check(daguBoardSmmuStreamsOverlap(0x0820u, 0x0402u, 0x0C22u, 0x0000u) != FALSE,
          "overlap predicate detects DPU unsec covering 0x0C22");
    Check(daguBoardSmmuStreamsOverlap(0x0820u, 0x0402u, 0x0821u, 0x0400u) == FALSE,
          "overlap predicate confirms DPU unsec and DPU sec are disjoint");
    Check(daguBoardSmmuStreamsOverlap(0x2100u, 0x0400u, 0x2500u, 0x0000u) != FALSE,
          "overlap predicate detects Venus NS covering 0x2500");

    const UINT32 nApps = (UINT32)ARRAY_SIZE(kDaguAppsSmmuStreams);
    CheckU32(nApps, DAGU_BOARD_APPS_SMMU_STREAM_COUNT, "kDaguAppsSmmuStreams count == 23");
    Check(nApps <= DAGU_BOARD_APPS_SMMU_NUM_SMRG, "Apps SMMU streams fit inside 87 SMR groups");

    for (UINT32 i = 0u; i < nApps; ++i) {
        const DaguBoardSmmuStream &s = kDaguAppsSmmuStreams[i];
        Check(s.name != nullptr && s.name[0] != '\0', "Apps SMMU stream has name");
        Check(s.sid <= DAGU_BOARD_APPS_SMMU_SID_MASK, "Apps SMMU SID fits 15-bit field");
        Check(s.mask <= DAGU_BOARD_APPS_SMMU_SID_MASK, "Apps SMMU mask fits 15-bit field");
        CheckU32((UINT32)(s.sid & s.mask), 0u,
                 "Apps SMMU SID is canonically pre-masked ((sid & mask) == 0)");
        CheckU32(s.oasBits, DAGU_BOARD_APPS_SMMU_OAS_BITS, "Apps SMMU stream OAS == 36 bits");
        if (s.iovaLimit != 0ULL) {
            Check(s.iovaBase < s.iovaLimit, "Apps SMMU stream IOVA base < limit");
        }
    }

    /* Exhaustive pairwise SMR mask-overlap conflict check on Apps SMMU (190 pairs). */
    UINT32 appsPairs = 0u;
    bool appsConflict = false;
    bool appsDupName = false;
    for (UINT32 i = 0u; i < nApps; ++i) {
        for (UINT32 j = i + 1u; j < nApps; ++j) {
            appsPairs++;
            const DaguBoardSmmuStream &a = kDaguAppsSmmuStreams[i];
            const DaguBoardSmmuStream &b = kDaguAppsSmmuStreams[j];
            const UINT32 disjointBits =
                ((UINT32)(a.sid ^ b.sid)) & ~((UINT32)(a.mask | b.mask)) & 0x7FFFu;
            if (disjointBits == 0u || daguBoardSmmuStreamsOverlap(a.sid, a.mask, b.sid, b.mask)) {
                fprintf(stderr, "  SMMU conflict: %s (0x%04x/0x%04x) vs %s (0x%04x/0x%04x)\n",
                        a.name, (unsigned)a.sid, (unsigned)a.mask, b.name, (unsigned)b.sid,
                        (unsigned)b.mask);
                appsConflict = true;
            }
            if (strcmp(a.name, b.name) == 0) appsDupName = true;
        }
    }
    CheckU32(appsPairs, (nApps * (nApps - 1u)) / 2u, "all Apps SMMU stream pairs checked");
    Check(!appsConflict, "ZERO Apps SMMU (sid, mask) overlap conflicts");
    Check(!appsDupName, "ZERO duplicate Apps SMMU stream names");

    /* Pin key active driver stream policies. */
    const DaguBoardSmmuStream *usb = FindAppsSmmuByName("usb0");
    Check(usb != nullptr && usb->sid == 0x0000u && usb->mask == 0u &&
              usb->mode == DAGU_BOARD_SMMU_BYPASS,
          "USB0 stream is 0x0000 mask 0 Bypass");
    const DaguBoardSmmuStream *ufs = FindAppsSmmuByName("ufs_card");
    Check(ufs != nullptr && ufs->sid == 0x00E0u && ufs->mask == 0u &&
              ufs->mode == DAGU_BOARD_SMMU_BYPASS && ufs->protectedStream != FALSE,
          "UFS stream is 0x00E0 mask 0 Bypass + protected");
    const DaguBoardSmmuStream *dpuU = FindAppsSmmuByName("dpu_unsec");
    Check(dpuU != nullptr && dpuU->sid == 0x0820u && dpuU->mask == 0x0402u &&
              dpuU->mode == DAGU_BOARD_SMMU_TRANSLATE && dpuU->actlr == 0x0103u &&
              dpuU->oasBits == 36u,
          "DPU unsec is 0x0820 mask 0x0402 Translate ACTLR=0x103 36-bit OAS");
    const DaguBoardSmmuStream *dpuS = FindAppsSmmuByName("dpu_sec");
    Check(dpuS != nullptr && dpuS->sid == 0x0821u && dpuS->mask == 0x0400u &&
              dpuS->mode == DAGU_BOARD_SMMU_PROTECTED && dpuS->immutable != FALSE,
          "DPU sec is 0x0821 mask 0x0400 Protected/Immutable");
    const DaguBoardSmmuStream *adsp = FindAppsSmmuByName("adsp_lpass");
    Check(adsp != nullptr && adsp->sid == 0x1801u && adsp->mask == 0u &&
              adsp->mode == DAGU_BOARD_SMMU_BYPASS,
          "ADSP is 0x1801 exact mask 0 Bypass");
    const DaguBoardSmmuStream *wifi = FindAppsSmmuByName("pcie0_wifi");
    Check(wifi != nullptr && wifi->sid == 0x1C01u && wifi->mask == 0u &&
              wifi->mode == DAGU_BOARD_SMMU_TRANSLATE,
          "PCIe0 EP is 0x1C01 mask 0 Translate (NEVER Bypass)");
    const DaguBoardSmmuStream *venus = FindAppsSmmuByName("venus_ns");
    Check(venus != nullptr && venus->sid == 0x2100u && venus->mask == 0x0400u &&
              venus->mode == DAGU_BOARD_SMMU_TRANSLATE && venus->actlr == 0x0103u,
          "Venus NS is 0x2100 mask 0x0400 Translate ACTLR=0x103");

    /* SLPI FastRPC compute-cb13..15 (fdt.dts:7532-7557, label "sdsprpc-smd", iommus mask 00):
     * bypass with an exact (mask 0) match, neither protectedStream nor immutable, and each SID
     * owns exactly one table row so no other stream can double-match it. */
    CheckU32(DAGU_BOARD_SMMU_SID_SLPI_FASTRPC_CB13, 0x0541u, "SLPI FastRPC cb13 SID macro 0x541");
    CheckU32(DAGU_BOARD_SMMU_SID_SLPI_FASTRPC_CB14, 0x0542u, "SLPI FastRPC cb14 SID macro 0x542");
    CheckU32(DAGU_BOARD_SMMU_SID_SLPI_FASTRPC_CB15, 0x0543u, "SLPI FastRPC cb15 SID macro 0x543");
    CheckU32(DAGU_BOARD_SMMU_MASK_SLPI_FASTRPC, 0u, "SLPI FastRPC SMR mask macro is 0");

    const CHAR8 *const kSlpiNames[3] = { "slpi_fastrpc_cb13", "slpi_fastrpc_cb14",
                                         "slpi_fastrpc_cb15" };
    const UINT16 kSlpiSids[3] = { 0x0541u, 0x0542u, 0x0543u };
    for (UINT32 i = 0u; i < 3u; ++i) {
        const DaguBoardSmmuStream *slpi = FindAppsSmmuByName(kSlpiNames[i]);
        Check(slpi != nullptr, "SLPI FastRPC compute-cb stream present in kDaguAppsSmmuStreams");
        if (slpi != nullptr) {
            CheckU32(slpi->sid, kSlpiSids[i], "SLPI FastRPC SID matches fdt.dts:7532-7557");
            CheckU32(slpi->mask, 0u, "SLPI FastRPC SMR mask == 0 (exact stream match)");
            CheckU32((UINT32)slpi->mode, (UINT32)DAGU_BOARD_SMMU_BYPASS,
                     "SLPI FastRPC stream is Bypass");
            CheckU32(slpi->actlr, 0u, "SLPI FastRPC stream needs no CBn_ACTLR");
            CheckU32(slpi->oasBits, 36u, "SLPI FastRPC stream OAS == 36 bits");
            CheckU64(slpi->iovaBase, 0ULL, "SLPI FastRPC stream has no Stage-1 IOVA base");
            CheckU64(slpi->iovaLimit, 0ULL, "SLPI FastRPC stream has no Stage-1 IOVA limit");
            Check(slpi->protectedStream == FALSE, "SLPI FastRPC stream is not protectedStream");
            Check(slpi->immutable == FALSE, "SLPI FastRPC stream is not immutable/TZ-owned");
        }
        /* Each SID must match exactly one row -- its own -- and no protected row at all. */
        UINT32 slpiHits = 0u;
        for (UINT32 j = 0u; j < nApps; ++j) {
            if (daguBoardSmmuStreamsOverlap(kSlpiSids[i], 0u, kDaguAppsSmmuStreams[j].sid,
                                            kDaguAppsSmmuStreams[j].mask)) {
                slpiHits++;
                Check(kDaguAppsSmmuStreams[j].protectedStream == FALSE,
                      "SLPI FastRPC SID is never claimed by a protectedStream row");
            }
        }
        CheckU32(slpiHits, 1u, "SLPI FastRPC SID matches exactly one Apps SMMU table entry");
    }

    /* Every one of the 17 firmware-protected SIDs must match exactly 1 protectedStream==TRUE row. */
    for (UINT32 p = 0u; p < ARRAY_SIZE(kDaguAppsSmmuProtectedSids); ++p) {
        const UINT16 psid = kDaguAppsSmmuProtectedSids[p];
        UINT32 hits = 0u;
        bool hitProtected = false;
        for (UINT32 i = 0u; i < nApps; ++i) {
            if (daguBoardSmmuStreamsOverlap(psid, 0u, kDaguAppsSmmuStreams[i].sid,
                                            kDaguAppsSmmuStreams[i].mask)) {
                hits++;
                hitProtected = (kDaguAppsSmmuStreams[i].protectedStream != FALSE);
            }
        }
        CheckU32(hits, 1u, "protected firmware SID matches exactly one Apps SMMU table entry");
        Check(hitProtected, "matched Apps SMMU table entry has protectedStream==TRUE");
    }

    /* Separate GPU SMMU (0x03DA0000) pairwise disjointness & non-overlap with Apps SMMU. */
    Check(!RangesOverlap(DAGU_BOARD_GPU_SMMU_BASE, DAGU_BOARD_GPU_SMMU_SIZE,
                         DAGU_BOARD_APPS_SMMU_BASE, DAGU_BOARD_APPS_SMMU_SIZE),
          "GPU SMMU 0x03DA0000 and Apps SMMU 0x15000000 are disjoint controllers");
    const UINT32 nGpu = (UINT32)ARRAY_SIZE(kDaguGpuSmmuStreams);
    CheckU32(nGpu, DAGU_BOARD_GPU_SMMU_STREAM_COUNT, "kDaguGpuSmmuStreams count == 4");
    bool gpuConflict = false;
    for (UINT32 i = 0u; i < nGpu; ++i) {
        CheckU32((UINT32)(kDaguGpuSmmuStreams[i].sid & kDaguGpuSmmuStreams[i].mask), 0u,
                 "GPU SMMU SID pre-masked");
        for (UINT32 j = i + 1u; j < nGpu; ++j) {
            if (daguBoardSmmuStreamsOverlap(kDaguGpuSmmuStreams[i].sid, kDaguGpuSmmuStreams[i].mask,
                                            kDaguGpuSmmuStreams[j].sid,
                                            kDaguGpuSmmuStreams[j].mask)) {
                gpuConflict = true;
            }
        }
    }
    Check(!gpuConflict, "ZERO GPU SMMU (sid, mask) overlap conflicts");
}

/* ============================================================================================
 * Suite 4: DaguPasMap.h
 * ============================================================================================ */
void CheckPolicyEqual(const QcomPasPolicy &got, const QcomPasPolicy &want, const CHAR8 *label)
{
    CheckU32((UINT32)got.metaPolicy, (UINT32)want.metaPolicy, label);
    CheckU32((UINT32)got.memSetupPolicy, (UINT32)want.memSetupPolicy, label);
    CheckU32((UINT32)got.placePolicy, (UINT32)want.placePolicy, label);
    CheckU32((UINT32)got.bssPolicy, (UINT32)want.bssPolicy, label);
    CheckU32((UINT32)got.spanAlign, (UINT32)want.spanAlign, label);
    CheckU32((UINT32)got.cleanPolicy, (UINT32)want.cleanPolicy, label);
    CheckU64(got.tailMetaBytes, want.tailMetaBytes, label);
    Check((got.retainMeta != FALSE) == (want.retainMeta != FALSE), label);
}

void TestPasMap()
{
    const UINT32 nPas = (UINT32)ARRAY_SIZE(kDaguPasRegions);
    CheckU32(nPas, DAGU_BOARD_PAS_REGION_COUNT, "kDaguPasRegions count == 3");

    for (UINT32 i = 0u; i < nPas; ++i) {
        const DaguBoardPasRegion &r = kDaguPasRegions[i];
        Check(r.name != nullptr && r.name[0] != '\0', "PAS region has name");
        Check(r.pasId > 0u, "PAS ID > 0");
        Check(r.carveoutSize > 0ULL, "PAS carveout size > 0");
        Check((r.carveoutPhys & 0xFFFULL) == 0ULL, "PAS carveout phys 4 KiB aligned");
        Check((r.carveoutSize & 0xFFFULL) == 0ULL, "PAS carveout size 4 KiB aligned");
        Check(r.carveoutPhys + r.carveoutSize <= DAGU_BOARD_DRAM_BANK1_BASE,
              "PAS carveout strictly below XNU Bank 1 DRAM 0xC0000000");
        for (UINT32 j = i + 1u; j < nPas; ++j) {
            Check(r.pasId != kDaguPasRegions[j].pasId, "ZERO duplicate PAS IDs");
            Check(strcmp(r.name, kDaguPasRegions[j].name) != 0, "ZERO duplicate PAS names");
            Check(!RangesOverlap(r.carveoutPhys, r.carveoutSize, kDaguPasRegions[j].carveoutPhys,
                                 kDaguPasRegions[j].carveoutSize),
                  "ZERO overlapping PAS physical carveouts");
        }
    }

    /* Exact agreement with live QcomPas.cpp policies and DaguPowerMap reserved memory. */
    CheckU32(kDaguPasRegions[0].pasId, 1u, "PAS[0] is ADSP (1)");
    CheckU64(kDaguPasRegions[0].carveoutPhys, 0x8BB00000ULL, "ADSP carveout base 0x8BB00000");
    CheckU64(kDaguPasRegions[0].carveoutSize, 0x02500000ULL, "ADSP carveout size 37 MiB");
    CheckStr(kDaguPasRegions[0].firmwarePath, "image/adsp.mdt", "ADSP firmware path");
    CheckPolicyEqual(kDaguPasRegions[0].policy, kQcomPasAdspPolicy,
                     "ADSP policy matches live kQcomPasAdspPolicy");

    CheckU32(kDaguPasRegions[1].pasId, 9u, "PAS[1] is Venus/IRIS2 (9)");
    CheckU64(kDaguPasRegions[1].carveoutPhys, 0x86E00000ULL, "Venus carveout base 0x86E00000");
    CheckU64(kDaguPasRegions[1].carveoutSize, 0x00500000ULL, "Venus carveout size 5 MiB");
    CheckU32((UINT32)kDaguPasRegions[1].elfClass, (UINT32)DAGU_BOARD_PAS_ELF32_OR_ELF64,
             "Venus accepts ELF32 or ELF64");
    CheckPolicyEqual(kDaguPasRegions[1].policy, kQcomPasVenusPolicy,
                     "Venus policy matches live kQcomPasVenusPolicy");

    CheckU32(kDaguPasRegions[2].pasId, 13u, "PAS[2] is GPU ZAP (13)");
    CheckU64(kDaguPasRegions[2].carveoutPhys, 0x8681A000ULL, "GPU ZAP carveout base 0x8681A000");
    CheckU64(kDaguPasRegions[2].carveoutSize, 0x00002000ULL, "GPU ZAP carveout size 8 KiB");
    CheckPolicyEqual(kDaguPasRegions[2].policy, kQcomPasZapPolicy,
                     "GPU ZAP policy matches live kQcomPasZapPolicy");

    /* Cross-check every PAS carveout against DaguPowerMap.h kDaguReservedMemory[]. */
    const CHAR8 *const kResNames[3] = { "pil_adsp", "pil_video", "pil_gpu_zap" };
    for (UINT32 i = 0u; i < 3u; ++i) {
        const DaguBoardReservedMem *rm = FindReservedMem(kResNames[i]);
        Check(rm != nullptr, "PAS carveout present in kDaguReservedMemory");
        if (rm != nullptr) {
            CheckU64(rm->physBase, kDaguPasRegions[i].carveoutPhys,
                     "reserved-memory base agrees with DaguPasMap");
            CheckU64(rm->size, kDaguPasRegions[i].carveoutSize,
                     "reserved-memory size agrees with DaguPasMap");
            Check(rm->noMap != FALSE, "PAS carveout marked no-map");
        }
    }
}

/* ============================================================================================
 * Suite 5: DaguPowerMap.h (SPMI + RPMh + Reserved Memory)
 * ============================================================================================ */
void TestPowerMap()
{
    /* ---- 5a. SPMI Peripherals ---- */
    const UINT32 nSpmi = (UINT32)ARRAY_SIZE(kDaguSpmiPeripherals);
    CheckU32(nSpmi, DAGU_BOARD_SPMI_PERIPH_COUNT, "kDaguSpmiPeripherals count == 9");
    for (UINT32 i = 0u; i < nSpmi; ++i) {
        const DaguBoardSpmiPeripheral &sp = kDaguSpmiPeripherals[i];
        Check(sp.name != nullptr && sp.name[0] != '\0', "SPMI peripheral has name");
        Check(sp.sid <= 15u, "SPMI SID in 0..15");
        Check((sp.periphAddr & 0xFFu) == 0u && sp.periphAddr <= 0xFF00u,
              "SPMI peripheral address page-aligned within 16-bit PMIC space");
        Check(sp.ppid <= DAGU_SPMI_V5_PPID_MASK, "SPMI PPID in 12-bit 0..0x0FFF range");
        CheckU32(sp.ppid, daguSpmiV5Ppid(sp.sid, sp.periphAddr),
                 "SPMI PPID matches daguSpmiV5Ppid(sid, periphAddr)");
        for (UINT32 j = i + 1u; j < nSpmi; ++j) {
            Check(sp.ppid != kDaguSpmiPeripherals[j].ppid, "ZERO duplicate SPMI PPIDs");
            Check(strcmp(sp.name, kDaguSpmiPeripherals[j].name) != 0, "ZERO duplicate SPMI names");
        }
    }

    /* Cross-check charging writable registers map to writable==TRUE SMB5 peripherals. */
    const UINT16 chgrPpid = (UINT16)daguSpmiV5Ppid(DAGU_SMB5_SID, DAGU_CHG_REG_CHGR_FAST_CHARGE_CFG & 0xFF00u);
    const UINT16 usbinPpid = (UINT16)daguSpmiV5Ppid(DAGU_SMB5_SID, DAGU_CHG_REG_USBIN_CMD_IL & 0xFF00u);
    const DaguBoardSpmiPeripheral *chgr = FindSpmiByPpid(chgrPpid);
    const DaguBoardSpmiPeripheral *usbin = FindSpmiByPpid(usbinPpid);
    const DaguBoardSpmiPeripheral *rtc = FindSpmiByPpid(DAGU_RTC_PPID);
    const DaguBoardSpmiPeripheral *sdam = FindSpmiByPpid(DAGU_RTC_SDAM_PPID);
    Check(chgr != nullptr && chgr->writable != FALSE, "SMB5 CHGR (0x210) is writable (FCC)");
    Check(usbin != nullptr && usbin->writable != FALSE, "SMB5 USBIN (0x213) is writable (ICL/IL)");
    Check(rtc != nullptr && rtc->writable == FALSE, "PM8150 RTC (0x060) is strictly read-only");
    Check(sdam != nullptr && sdam->writable == FALSE, "PM8150 SDAM (0x0B1) is strictly read-only");

    /* ---- 5b. RPMh Rails & Clients ---- */
    const UINT32 nRails = (UINT32)ARRAY_SIZE(kDaguRpmhRails);
    CheckU32(nRails, DAGU_BOARD_RPMH_RAIL_COUNT, "kDaguRpmhRails count == 18");
    CheckU32(DAGU_BOARD_RPMH_CLIENT_COUNT, 7u, "RPMh client columns == 7 (USB..SLPI)");
    for (UINT32 i = 0u; i < nRails; ++i) {
        const DaguBoardRpmhRail &r = kDaguRpmhRails[i];
        Check(r.resourceName != nullptr, "RPMh rail name non-null");
        const UINTN len = strlen(r.resourceName);
        Check(len >= 1u && len <= dagu_qcom::kResourceNameBytes,
              "RPMh cmd-db resource name length in 1..8");
        Check((UINT32)r.client < DAGU_BOARD_RPMH_CLIENT_COUNT, "RPMh client valid");
        Check(r.minValue > 0u && r.minValue <= r.maxValue, "RPMh minValue in (0..maxValue]");
        if (r.kind == DAGU_BOARD_RPMH_RAIL_VRM) {
            CheckU32(r.minValue, r.maxValue, "VRM rail fixed target mV");
            Check(r.minValue >= 500u && r.minValue <= 3600u, "VRM mV in 500..3600 mV");
            CheckU32(r.vrmMode, DAGU_BOARD_POWER_VRM_MODE_HPM, "VRM rail mode == HPM(7)");
        } else {
            CheckU32(r.vrmMode, 0u, "ARC/RAW rail vrmMode == 0");
        }
        for (UINT32 j = i + 1u; j < nRails; ++j) {
            Check(!(r.client == kDaguRpmhRails[j].client &&
                    strcmp(r.resourceName, kDaguRpmhRails[j].resourceName) == 0),
                  "ZERO duplicate (client, resourceName) RPMh rail rows");
            /* VRM rails have no max-aggregator in DaguRpmh (raw SendActive); two clients must not
             * claim the same VRM regulator with conflicting target voltages. */
            if (r.kind == DAGU_BOARD_RPMH_RAIL_VRM &&
                kDaguRpmhRails[j].kind == DAGU_BOARD_RPMH_RAIL_VRM) {
                Check(strcmp(r.resourceName, kDaguRpmhRails[j].resourceName) != 0,
                      "ZERO conflicting VRM regulator ownership across clients");
            }
        }
    }

    /* Cross-check all 5 Bluetooth rails against DaguBtCore.h daguBtRailName/Millivolts. */
    for (UINT32 i = 0u; i < DAGU_BT_RAIL_COUNT; ++i) {
        const CHAR8 *btName = daguBtRailName(i);
        const UINT32 btMv = daguBtRailMillivolts(i);
        const DaguBoardRpmhRail *row = FindRpmhRail(DAGU_BOARD_RPMH_CLIENT_BLUETOOTH, btName);
        Check(row != nullptr, "BT RPMh rail present in kDaguRpmhRails");
        if (row != nullptr) {
            CheckU32(row->minValue, btMv, "BT RPMh rail mV agrees with DaguBtCore.h");
            CheckU32(row->vrmMode, DAGU_BT_VRM_MODE_HPM, "BT RPMh rail mode == HPM");
        }
    }

    /* Cross-check Audio ADSP lcx.lvl / lmx.lvl == DAGU_AUDIO_TURBO_LEVEL (384). */
    const DaguBoardRpmhRail *lcx = FindRpmhRail(DAGU_BOARD_RPMH_CLIENT_AUDIO, "lcx.lvl");
    const DaguBoardRpmhRail *lmx = FindRpmhRail(DAGU_BOARD_RPMH_CLIENT_AUDIO, "lmx.lvl");
    Check(lcx != nullptr && lcx->minValue == DAGU_AUDIO_TURBO_LEVEL &&
              lcx->maxValue == DAGU_AUDIO_TURBO_LEVEL,
          "ADSP lcx.lvl == DAGU_AUDIO_TURBO_LEVEL (384)");
    Check(lmx != nullptr && lmx->minValue == DAGU_AUDIO_TURBO_LEVEL &&
              lmx->maxValue == DAGU_AUDIO_TURBO_LEVEL,
          "ADSP lmx.lvl == DAGU_AUDIO_TURBO_LEVEL (384)");

    /* S3-1: the sensor DSP (PAS 12) votes the same two rails TURBO on its own client column,
     * so ClearClientVotes(kSlpi) cannot lower the ADSP's standing request. */
    const DaguBoardRpmhRail *slpiLcx = FindRpmhRail(DAGU_BOARD_RPMH_CLIENT_SLPI, "lcx.lvl");
    const DaguBoardRpmhRail *slpiLmx = FindRpmhRail(DAGU_BOARD_RPMH_CLIENT_SLPI, "lmx.lvl");
    Check(slpiLcx != nullptr && slpiLcx->kind == DAGU_BOARD_RPMH_RAIL_ARC &&
              slpiLcx->minValue == 384u && slpiLcx->maxValue == 384u,
          "SSC lcx.lvl is an ARC row fixed at TURBO 384");
    Check(slpiLmx != nullptr && slpiLmx->kind == DAGU_BOARD_RPMH_RAIL_ARC &&
              slpiLmx->minValue == 384u && slpiLmx->maxValue == 384u,
          "SSC lmx.lvl is an ARC row fixed at TURBO 384");
    Check(slpiLcx != nullptr && lcx != nullptr && slpiLcx->client != lcx->client,
          "SSC lcx.lvl shares the rail with the ADSP on a distinct client column");
    Check(slpiLmx != nullptr && lmx != nullptr && slpiLmx->client != lmx->client,
          "SSC lmx.lvl shares the rail with the ADSP on a distinct client column");

    /* Cross-check Video IRIS2 mmcx.lvl & mx.lvl bounds against Iris2Power.h kIris2OppTable[]. */
    UINT32 mmcxMin = 0xFFFFFFFFu, mmcxMax = 0u;
    UINT32 mxMin = 0xFFFFFFFFu, mxMax = 0u;
    for (UINT32 i = 0u; i < dagu_video::kIris2OppCount; ++i) {
        const dagu_video::Iris2OppEntry &opp = dagu_video::kIris2OppTable[i];
        if (opp.mmcx_vlvl < mmcxMin) mmcxMin = opp.mmcx_vlvl;
        if (opp.mmcx_vlvl > mmcxMax) mmcxMax = opp.mmcx_vlvl;
        if (opp.mx_vlvl < mxMin) mxMin = opp.mx_vlvl;
        if (opp.mx_vlvl > mxMax) mxMax = opp.mx_vlvl;
    }
    const DaguBoardRpmhRail *mmcx = FindRpmhRail(DAGU_BOARD_RPMH_CLIENT_VIDEO, "mmcx.lvl");
    const DaguBoardRpmhRail *mx = FindRpmhRail(DAGU_BOARD_RPMH_CLIENT_VIDEO, "mx.lvl");
    Check(mmcx != nullptr && mmcx->minValue == mmcxMin && mmcx->maxValue == mmcxMax,
          "IRIS2 mmcx.lvl min/max matches Iris2Power.h kIris2OppTable");
    Check(mx != nullptr && mx->minValue == mxMin && mx->maxValue == mxMax,
          "IRIS2 mx.lvl min/max matches Iris2Power.h kIris2OppTable");

    /* Cross-check USB0 ldoa18 is dagu's 800 mV (NOT reference board's 920 mV). */
    const DaguBoardRpmhRail *ldoa18 = FindRpmhRail(DAGU_BOARD_RPMH_CLIENT_USB, "ldoa18");
    Check(ldoa18 != nullptr && ldoa18->minValue == 800u,
          "USB0 ldoa18 is dagu 800 mV (DaguUsbHw.h:123)");

    /* ---- 5c. Reserved Physical Memory ---- */
    const UINT32 nMem = (UINT32)ARRAY_SIZE(kDaguReservedMemory);
    CheckU32(nMem, DAGU_BOARD_RESERVED_MEM_COUNT, "kDaguReservedMemory count == 9");
    for (UINT32 i = 0u; i < nMem; ++i) {
        const DaguBoardReservedMem &m = kDaguReservedMemory[i];
        Check(m.name != nullptr && m.name[0] != '\0', "reserved mem has name");
        Check(m.size > 0ULL, "reserved mem size > 0");
        Check((m.physBase & 0xFFFULL) == 0ULL, "reserved mem base 4 KiB aligned");
        Check((m.size & 0xFFFULL) == 0ULL, "reserved mem size 4 KiB aligned");
        Check(m.physBase + m.size <= DAGU_BOARD_DRAM_BANK1_BASE,
              "reserved mem strictly below XNU Bank 1 DRAM 0xC0000000");
        if (i + 1u < nMem) {
            Check(m.physBase + m.size <= kDaguReservedMemory[i + 1u].physBase,
                  "kDaguReservedMemory strictly sorted and non-overlapping");
        }
        for (UINT32 j = i + 1u; j < nMem; ++j) {
            Check(!RangesOverlap(m.physBase, m.size, kDaguReservedMemory[j].physBase,
                                 kDaguReservedMemory[j].size),
                  "ZERO overlapping reserved memory ranges");
            Check(strcmp(m.name, kDaguReservedMemory[j].name) != 0,
                  "ZERO duplicate reserved memory names");
        }
    }
}

} /* namespace */

int main()
{
    TestPinMap();
    TestBusMap();
    TestSmmuMap();
    TestPasMap();
    TestPowerMap();

    if (gFailures != 0u) {
        fprintf(stderr, "Board/dagu: FAILED (%u failure(s) out of %u checks)\n",
                (unsigned)gFailures, (unsigned)gChecks);
        return 1;
    }
    printf("Board/dagu: PASS (%u checks; pins=%u+%u lpi, qup_se=%u, i2c=%u, apps_smmu=%u, "
           "gpu_smmu=%u, pas=%u, spmi=%u, rpmh=%u, resmem=%u)\n",
           (unsigned)gChecks, (unsigned)DAGU_BOARD_PIN_COUNT, (unsigned)DAGU_BOARD_LPI_PIN_COUNT,
           (unsigned)DAGU_BOARD_QUP_SE_COUNT, (unsigned)DAGU_BOARD_I2C_DEVICE_COUNT,
           (unsigned)DAGU_BOARD_APPS_SMMU_STREAM_COUNT, (unsigned)DAGU_BOARD_GPU_SMMU_STREAM_COUNT,
           (unsigned)DAGU_BOARD_PAS_REGION_COUNT, (unsigned)DAGU_BOARD_SPMI_PERIPH_COUNT,
           (unsigned)DAGU_BOARD_RPMH_RAIL_COUNT, (unsigned)DAGU_BOARD_RESERVED_MEM_COUNT);
    return 0;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8250 ("kona"; dagu = Xiaomi Pad 6) — TRANSITION SHIM.
 *
 * The GCC and TLMM facts used to live in this header. They now live in:
 *
 *   package/qcom/clk/KonaClkTable.h      every GCC offset, vote bit, CBCR and GDSC
 *   package/qcom/pinctrl/QcomTlmm.h      the pin geometry, the ctl fields and the pad RMW
 *
 * This file keeps the OLD DAGU_* NAMES alive as aliases so the modules that have not been
 * migrated yet (Backlight, Touch/DaguTouchRuntime.cpp, Sensors/DaguFuelGauge.cpp,
 * Media/Audio/, Bluetooth/) keep compiling, byte for byte, against the same values. It defines
 * no numbers of its own: every alias resolves to a macro in one of the two headers above, so
 * there is exactly one place per fact where a wrong value could live.
 *
 * Two alias decisions worth stating, because they are not a straight rename:
 *
 *   DAGU_GCC_SIZE stays 0x60000. It is the window the QUP-only voters map, and growing it to the
 *   controller's full 0x1F0000 would silently enlarge every one of those mappings. New code that
 *   needs the whole controller (UFS, USB, PCIe above 0x90000) asks QcomClk for qcomGccWindow(),
 *   which is QCOM_GCC_WINDOW_BYTES.
 *
 *   DAGU_TLMM_SIZE is the whole 16 MiB controller window; per-pad mapping does not use it. New
 *   code goes through QcomTlmm, which maps one 4 KiB page per pad on demand.
 *
 * Deleting this header is the last step of the migration, not the first: nothing may be left
 * including it before the aliases go away.
 */
#ifndef DAGU_SM8250_QCOM_H
#define DAGU_SM8250_QCOM_H

#include "types.h"
#include "../../qcom/clk/KonaClkTable.h"
#include "../../qcom/pinctrl/QcomTlmm.h"

/* ---- GCC (global clock controller) ---- */
#define DAGU_GCC_BASE QCOM_GCC_BASE
/* The QUP-only subrange: what a driver that only votes 0x52008 actually maps. */
#define DAGU_GCC_SIZE QCOM_GCC_QUP_WINDOW_BYTES
/* One register enables every QUP branch this SoC's wrappers expose. */
#define DAGU_GCC_QUP_VOTE QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE

/* QUPv3 wrap 1 (backlight + fuel-gauge master): SE1 = i2c@a84000 (DTS qupv3_se9_i2c),
 * SE3 = i2c@a8c000 (DTS qupv3_se11_i2c), SE13 = i2c@a94000 (DTS qupv3_se13_i2c) carries the
 * BQ27Z561 fuel gauge as bus master. */
#define DAGU_VOTE_WRAP1_CORE_2X QCOM_GCC_VOTE_WRAP1_CORE_2X
#define DAGU_VOTE_WRAP1_CORE QCOM_GCC_VOTE_WRAP1_CORE
#define DAGU_VOTE_WRAP1_M_AHB QCOM_GCC_VOTE_WRAP1_M_AHB
#define DAGU_VOTE_WRAP1_S_AHB QCOM_GCC_VOTE_WRAP1_S_AHB
#define DAGU_VOTE_WRAP1_S1 QCOM_GCC_VOTE_WRAP1_S1
#define DAGU_VOTE_WRAP1_S3 QCOM_GCC_VOTE_WRAP1_S3
#define DAGU_VOTE_WRAP1_S5 QCOM_GCC_VOTE_WRAP1_S5
#define DAGU_VOTE_WRAP1_ALL                                                                        \
    (QCOM_GCC_VOTE_WRAP1_FABRIC | DAGU_VOTE_WRAP1_S1 | DAGU_VOTE_WRAP1_S3)
/* Just enough for the fuel-gauge probe: the fabric branches SE13 sits behind. */
#define DAGU_VOTE_WRAP1_FG (QCOM_GCC_VOTE_WRAP1_FABRIC | DAGU_VOTE_WRAP1_S5)

/* QUPv3 wrap 0 (touch + fuel-gauge slave): SE4 = spi@990000 (DTS qupv3_se4_spi);
 * SE0 = i2c@980000 (DTS qupv3_se0_i2c) reaches the BQ27Z561 as bus slave when the PMIC (SMB5)
 * drives the gauge. */
#define DAGU_VOTE_WRAP0_M_AHB QCOM_GCC_VOTE_WRAP0_M_AHB
#define DAGU_VOTE_WRAP0_S_AHB QCOM_GCC_VOTE_WRAP0_S_AHB
#define DAGU_VOTE_WRAP0_CORE QCOM_GCC_VOTE_WRAP0_CORE
#define DAGU_VOTE_WRAP0_CORE_2X QCOM_GCC_VOTE_WRAP0_CORE_2X
#define DAGU_VOTE_WRAP0_S0 QCOM_GCC_VOTE_WRAP0_S0
#define DAGU_VOTE_WRAP0_S1 QCOM_GCC_VOTE_WRAP0_S1
#define DAGU_VOTE_WRAP0_S3 QCOM_GCC_VOTE_WRAP0_S3
#define DAGU_VOTE_WRAP0_S4 QCOM_GCC_VOTE_WRAP0_S4
#define DAGU_VOTE_WRAP0_ALL (QCOM_GCC_VOTE_WRAP0_FABRIC | DAGU_VOTE_WRAP0_S4)
/* The four CS35L41 speakers hang off SE1 (i2c@984000) and SE3 (i2c@98c000), so the audio probe
 * needs the wrap0 fabric branches plus those two SE clocks and nothing else. */
#define DAGU_VOTE_WRAP0_AUDIO (QCOM_GCC_VOTE_WRAP0_FABRIC | DAGU_VOTE_WRAP0_S1 | DAGU_VOTE_WRAP0_S3)
/* Just enough for the fuel-gauge probe: the fabric branches SE0 sits behind. */
#define DAGU_VOTE_WRAP0_FG (QCOM_GCC_VOTE_WRAP0_FABRIC | DAGU_VOTE_WRAP0_S0)

/* ---- TLMM (pin controller, one 16 MiB window at pinctrl@f000000) ---- */
#define DAGU_TLMM_BASE QCOM_TLMM_BASE
#define DAGU_TLMM_SIZE QCOM_TLMM_SIZE
#define DAGU_TLMM_NORTH QCOM_TLMM_NORTH
#define DAGU_TLMM_SOUTH QCOM_TLMM_SOUTH
#define DAGU_TLMM_WEST QCOM_TLMM_WEST
#define DAGU_TLMM_GPIO_STRIDE QCOM_TLMM_STRIDE

/* Per-GPIO register block (pinctrl-msm.c: ctl_reg, io_reg, intr_cfg, intr_status). */
#define DAGU_TLMM_CTL QCOM_TLMM_CTL
#define DAGU_TLMM_IO QCOM_TLMM_IO
#define DAGU_TLMM_INTR_CFG QCOM_TLMM_INTR_CFG
#define DAGU_TLMM_INTR_STATUS QCOM_TLMM_INTR_STATUS

/* Pull field 1:0 of the ctl word: 0 = NO_PULL, 1 = PULL_DOWN, 2 = KEEPER, 3 = PULL_UP. 2 is NOT
 * pull-up -- a keeper only holds the last driven level, so a pin with no external driver is left
 * floating. See QcomTlmm.h (D6-2). */
#define DAGU_TLMM_PULL_NONE QCOM_TLMM_PULL_NONE
#define DAGU_TLMM_PULL_DOWN QCOM_TLMM_PULL_DOWN
#define DAGU_TLMM_PULL_KEEPER QCOM_TLMM_PULL_KEEPER
#define DAGU_TLMM_PULL_UP QCOM_TLMM_PULL_UP

#define DAGU_TLMM_CFG_PULL_MASK QCOM_TLMM_CFG_PULL_MASK
#define DAGU_TLMM_CFG_FUNC_MASK QCOM_TLMM_CFG_FUNC_MASK
#define DAGU_TLMM_CFG_DRIVE_MASK QCOM_TLMM_CFG_DRV_MASK
#define DAGU_TLMM_CFG_OE QCOM_TLMM_CFG_OE
#define DAGU_TLMM_IO_IN QCOM_TLMM_IO_IN
#define DAGU_TLMM_IO_OUT QCOM_TLMM_IO_OUT

/* Atomic-pad address and ctl-word helpers. Both are thin aliases of QcomTlmm's pure helpers, so a
 * caller cannot end up with a second encoder that disagrees with the driver's. */
static inline UINT64 dagu_tlmm_pin_base(UINT32 tile, UINT32 gpio)
{
    return qcomTlmmPinBase(tile, gpio);
}

static inline UINT32 dagu_tlmm_pin_cfg(UINT32 func, UINT32 pull, UINT32 drive, INT32 output)
{
    /* The old signature took `output` as an INT32 truthy flag (0 = input, non-zero = output),
     * which is exactly QcomTlmm's BOOL minus the type. */
    return qcomTlmmEncodeCtl(func, pull, drive, (output != 0) ? TRUE : FALSE);
}

#endif /* DAGU_SM8250_QCOM_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8250 ("kona"; dagu = Xiaomi Pad 6) global clock controller and TLMM pin
 * controller facts, header-only so the backlight and later board drivers
 * (Touch) share one copy.
 *
 * Sources: Linux gcc-kona.c (GCC at 0x100000; every QUP branch is voted
 * through enable_reg 0x52008 -- core_2x BIT(18), core BIT(19), m_ahb BIT(20),
 * s_ahb BIT(21), s1 BIT(23), s3 BIT(25), s5 BIT(27) on wrap1, m_ahb BIT(6), s_ahb BIT(7),
 * core BIT(8), core_2x BIT(9), s4 BIT(14), s0 BIT(10) on wrap0), pinctrl-kona.c
 * (WEST +0x00100000, SOUTH +0x00500000, NORTH +0x00900000; one 0x1000-byte
 * register block per GPIO) and this board's device tree (qcom,gcc@100000,
 * pinctrl@f000000). Nothing here touches hardware: callers map the windows and
 * do the read-modify-write themselves. */
#ifndef DAGU_SM8250_QCOM_H
#define DAGU_SM8250_QCOM_H
#include "types.h"

/* ---- GCC (global clock controller) ---- */
#define DAGU_GCC_BASE 0x00100000ULL
#define DAGU_GCC_SIZE ((UINT32)0x60000u)
/* One register enables every QUP branch this SoC's wrappers expose. */
#define DAGU_GCC_QUP_VOTE ((UINT32)0x52008u)

/* QUPv3 wrap 1 (backlight + fuel-gauge master): SE1 = i2c@a84000 (DTS
 * qupv3_se9_i2c) and SE3 = i2c@a8c000 (DTS qupv3_se11_i2c); SE13 = i2c@a94000
 * (DTS qupv3_se13_i2c) carries the BQ27Z561 fuel gauge as bus master. */
#define DAGU_VOTE_WRAP1_CORE_2X BIT(18)
#define DAGU_VOTE_WRAP1_CORE BIT(19)
#define DAGU_VOTE_WRAP1_M_AHB BIT(20)
#define DAGU_VOTE_WRAP1_S_AHB BIT(21)
#define DAGU_VOTE_WRAP1_S1 BIT(23)
#define DAGU_VOTE_WRAP1_S3 BIT(25)
#define DAGU_VOTE_WRAP1_S5 BIT(27)
#define DAGU_VOTE_WRAP1_ALL                                                                        \
    (DAGU_VOTE_WRAP1_CORE_2X | DAGU_VOTE_WRAP1_CORE | DAGU_VOTE_WRAP1_M_AHB | DAGU_VOTE_WRAP1_S_AHB | \
     DAGU_VOTE_WRAP1_S1 | DAGU_VOTE_WRAP1_S3)
/* Just enough for the fuel-gauge probe: the fabric branches SE13 sits behind. */
#define DAGU_VOTE_WRAP1_FG                                                                         \
    (DAGU_VOTE_WRAP1_CORE_2X | DAGU_VOTE_WRAP1_CORE | DAGU_VOTE_WRAP1_M_AHB | DAGU_VOTE_WRAP1_S_AHB | \
     DAGU_VOTE_WRAP1_S5)

/* QUPv3 wrap 0 (touch + fuel-gauge slave): SE4 = spi@990000 (DTS
 * qupv3_se4_spi); SE0 = i2c@980000 (DTS qupv3_se0_i2c) reaches the BQ27Z561 as
 * bus slave when the PMIC (SMB5) drives the gauge. */
#define DAGU_VOTE_WRAP0_M_AHB BIT(6)
#define DAGU_VOTE_WRAP0_S_AHB BIT(7)
#define DAGU_VOTE_WRAP0_CORE BIT(8)
#define DAGU_VOTE_WRAP0_CORE_2X BIT(9)
#define DAGU_VOTE_WRAP0_S0 BIT(10)
#define DAGU_VOTE_WRAP0_S1 BIT(11)
#define DAGU_VOTE_WRAP0_S3 BIT(13)
#define DAGU_VOTE_WRAP0_S4 BIT(14)
#define DAGU_VOTE_WRAP0_ALL                                                                        \
    (DAGU_VOTE_WRAP0_M_AHB | DAGU_VOTE_WRAP0_S_AHB | DAGU_VOTE_WRAP0_CORE | DAGU_VOTE_WRAP0_CORE_2X | \
     DAGU_VOTE_WRAP0_S4)
/* The four CS35L41 speakers hang off SE1 (i2c@984000) and SE3 (i2c@98c000), so the audio
 * probe needs the wrap0 fabric branches plus those two SE clocks and nothing else. */
#define DAGU_VOTE_WRAP0_AUDIO                                                                      \
    (DAGU_VOTE_WRAP0_M_AHB | DAGU_VOTE_WRAP0_S_AHB | DAGU_VOTE_WRAP0_CORE |                        \
     DAGU_VOTE_WRAP0_CORE_2X | DAGU_VOTE_WRAP0_S1 | DAGU_VOTE_WRAP0_S3)
/* Just enough for the fuel-gauge probe: the fabric branches SE0 sits behind. */
#define DAGU_VOTE_WRAP0_FG                                                                         \
    (DAGU_VOTE_WRAP0_M_AHB | DAGU_VOTE_WRAP0_S_AHB | DAGU_VOTE_WRAP0_CORE | DAGU_VOTE_WRAP0_CORE_2X | \
     DAGU_VOTE_WRAP0_S0)

/* ---- TLMM (pin controller, one 16 MiB window at pinctrl@f000000) ---- */
#define DAGU_TLMM_BASE 0x0f000000ULL
#define DAGU_TLMM_SIZE ((UINT32)0x1000000u)
#define DAGU_TLMM_NORTH ((UINT32)0x900000u)
#define DAGU_TLMM_SOUTH ((UINT32)0x500000u)
#define DAGU_TLMM_WEST ((UINT32)0x100000u)
#define DAGU_TLMM_GPIO_STRIDE ((UINT32)0x1000u)

/* Per-GPIO register block (pinctrl-msm.c: ctl_reg, io_reg, intr_cfg, intr_status). */
#define DAGU_TLMM_CTL ((UINT32)0x0u)   /* pull 1:0, func 5:2, drive 8:6 (mA/2-1), OE 9 */
#define DAGU_TLMM_IO ((UINT32)0x4u)   /* bit 0 in, bit 1 out */
#define DAGU_TLMM_INTR_CFG ((UINT32)0x8u)
#define DAGU_TLMM_INTR_STATUS ((UINT32)0xcu)

/* Pull field 1:0 of the ctl word. pinctrl-msm.c (msm_pinconf_pull) and pinctrl-kona.c agree on
 * kona/SM8250: 0 = NO_PULL, 1 = PULL_DOWN, 2 = KEEPER, 3 = PULL_UP. 2 is NOT pull-up -- a keeper
 * only holds the last driven level, so a pin with no external driver is left floating. */
#define DAGU_TLMM_PULL_NONE ((UINT32)0u)
#define DAGU_TLMM_PULL_DOWN ((UINT32)1u)
#define DAGU_TLMM_PULL_KEEPER ((UINT32)2u)
#define DAGU_TLMM_PULL_UP ((UINT32)3u)

#define DAGU_TLMM_CFG_PULL_MASK ((UINT32)0x3u)
#define DAGU_TLMM_CFG_FUNC_MASK ((UINT32)0xfu << 2)
#define DAGU_TLMM_CFG_DRIVE_MASK ((UINT32)0x7u << 6)
#define DAGU_TLMM_CFG_OE BIT(9)
#define DAGU_TLMM_IO_IN BIT(0)
#define DAGU_TLMM_IO_OUT BIT(1)

/* Physical base of one GPIO's 0x1000-byte register block. */
static inline UINT64 dagu_tlmm_pin_base(UINT32 tile, UINT32 gpio)
{
    return DAGU_TLMM_BASE + (UINT64)tile + (UINT64)gpio * DAGU_TLMM_GPIO_STRIDE;
}

/* ctl word: function slot 0..15, pull 0 none/1 down/2 keeper/3 up (DAGU_TLMM_PULL_*), drive code
 * mA/2-1, OE for an output. */
static inline UINT32 dagu_tlmm_pin_cfg(UINT32 func, UINT32 pull, UINT32 drive, INT32 output)
{
    return ((drive & 7u) << 6) | ((func & 15u) << 2) | ((pull & 3u)) |
           ((output != 0) ? DAGU_TLMM_CFG_OE : (UINT32)0u);
}

#endif /* DAGU_SM8250_QCOM_H */

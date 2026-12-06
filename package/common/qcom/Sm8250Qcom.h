/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* SM8250 ("kona"; dagu = Xiaomi Pad 6) global clock controller and TLMM pin
 * controller facts, header-only so the backlight and later board drivers
 * (Touch) share one copy.
 *
 * Sources: Linux gcc-kona.c (GCC at 0x100000; every QUP branch is voted
 * through enable_reg 0x52008 -- core_2x BIT(18), core BIT(19), m_ahb BIT(20),
 * s_ahb BIT(21), s1 BIT(23), s3 BIT(25) on wrap1, m_ahb BIT(6), s_ahb BIT(7),
 * core BIT(8), core_2x BIT(9), s4 BIT(14) on wrap0), pinctrl-kona.c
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

/* QUPv3 wrap 1 (backlight): SE1 = i2c@a84000 (DTS qupv3_se9_i2c) and
 * SE3 = i2c@a8c000 (DTS qupv3_se11_i2c). */
#define DAGU_VOTE_WRAP1_CORE_2X BIT(18)
#define DAGU_VOTE_WRAP1_CORE BIT(19)
#define DAGU_VOTE_WRAP1_M_AHB BIT(20)
#define DAGU_VOTE_WRAP1_S_AHB BIT(21)
#define DAGU_VOTE_WRAP1_S1 BIT(23)
#define DAGU_VOTE_WRAP1_S3 BIT(25)
#define DAGU_VOTE_WRAP1_ALL                                                                        \
    (DAGU_VOTE_WRAP1_CORE_2X | DAGU_VOTE_WRAP1_CORE | DAGU_VOTE_WRAP1_M_AHB | DAGU_VOTE_WRAP1_S_AHB | \
     DAGU_VOTE_WRAP1_S1 | DAGU_VOTE_WRAP1_S3)

/* QUPv3 wrap 0 (touch): SE4 = spi@990000 (DTS qupv3_se4_spi). */
#define DAGU_VOTE_WRAP0_M_AHB BIT(6)
#define DAGU_VOTE_WRAP0_S_AHB BIT(7)
#define DAGU_VOTE_WRAP0_CORE BIT(8)
#define DAGU_VOTE_WRAP0_CORE_2X BIT(9)
#define DAGU_VOTE_WRAP0_S4 BIT(14)
#define DAGU_VOTE_WRAP0_ALL                                                                        \
    (DAGU_VOTE_WRAP0_M_AHB | DAGU_VOTE_WRAP0_S_AHB | DAGU_VOTE_WRAP0_CORE | DAGU_VOTE_WRAP0_CORE_2X | \
     DAGU_VOTE_WRAP0_S4)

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

/* ctl word: function slot 0..15, pull 0 none/1 down/2 up, drive code mA/2-1, OE for an output. */
static inline UINT32 dagu_tlmm_pin_cfg(UINT32 func, UINT32 pull, UINT32 drive, INT32 output)
{
    return ((drive & 7u) << 6) | ((func & 15u) << 2) | ((pull & 3u)) |
           ((output != 0) ? DAGU_TLMM_CFG_OE : (UINT32)0u);
}

#endif /* DAGU_SM8250_QCOM_H */

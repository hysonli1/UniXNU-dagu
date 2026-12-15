/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Dagu (Xiaomi Pad 6 / SM8250 "kona") touch-controller board facts: the register windows, the SPI wire parameters, the
 * GPIOs and the panel geometry the Himax HX83121A reports against.
 *
 * Sources: this board's device tree (spi@990000 = qupv3_se4_spi, qup wrapper at 0x9c0000, pinctrl@f000000) and the
 * controller's HID descriptor (logical maximum 12800 x 20480 = panel pixels x 8 sub-pixel units). Nothing here touches
 * hardware: the owner maps SE_BASE/QUP_BASE, routes GPIO_FIRST..GPIO_FIRST+COUNT-1 to the QUP4 SPI function, and drives
 * IRQ_GPIO as an input and RST_GPIO as an output.
 *
 * GCC and TLMM facts are NOT restated here any more: the vote mask comes from KonaClkTable.h and
 * every pin constant from QcomTlmm.h, so a board row cannot drift from the driver that programs
 * it. The pull/drive names below are aliases, not values -- in particular DAGU_TOUCH_PULL_UP is
 * QCOM_TLMM_PULL_UP (3). Through Wave 0 it was the literal 2, which on this controller is KEEPER:
 * the reset line was held at its last driven level instead of being pulled up, so a panel that
 * came out of reset low stayed low (bug D6-2). */
#ifndef DAGU_TOUCH_BOARD_H
#define DAGU_TOUCH_BOARD_H
#include "types.h"
#include "../_Qcom/clk/KonaClkTable.h"
#include "../_Qcom/pinctrl/QcomTlmm.h"

/* ---- QUPv3 wrap 0, serial engine 4 (spi@990000) ---- */
#define DAGU_TOUCH_SE_BASE 0x00990000ULL
#define DAGU_TOUCH_SE_SIZE ((UINT32)0x4000u)
#define DAGU_TOUCH_QUP_BASE 0x009c0000ULL
#define DAGU_TOUCH_QUP_SIZE ((UINT32)0x2000u)
/* Every QUP branch of wrap 0 is voted on through DAGU_GCC_BASE + DAGU_GCC_QUP_VOTE. */
#define DAGU_TOUCH_GCC_VOTE                                                                        \
    (QCOM_GCC_VOTE_WRAP0_FABRIC | QCOM_GCC_VOTE_WRAP0_S4)

/* ---- SPI wire ---- */
#define DAGU_TOUCH_SPI_MAX_HZ ((UINT32)4000000u)
/* SPI_MODE_3 = CPOL=1, CPHA=1: the HX83121A samples on the second (trailing) clock edge of a clock that idles high. */
#define DAGU_TOUCH_SPI_CPOL 1u
#define DAGU_TOUCH_SPI_CPHA 1u
#define DAGU_TOUCH_SPI_MODE ((DAGU_TOUCH_SPI_CPOL << 1) | DAGU_TOUCH_SPI_CPHA)
#define DAGU_TOUCH_SPI_CS 0u
/* One 8-bit word per FIFO word (no packing): the bus master is 8 bits wide on this board. */
#define DAGU_TOUCH_SPI_BPW 8u

/* ---- SPI GPIOs: 8/9/10/11 = MISO/MOSI/CLK/CS on TLMM north, function 1 = qup4 ---- */
#define DAGU_TOUCH_SPI_GPIO_FIRST 8u
#define DAGU_TOUCH_SPI_GPIO_COUNT 4u
#define DAGU_TOUCH_SPI_TILE QCOM_TLMM_NORTH
#define DAGU_TOUCH_QUP4_FUNC 1u
/* The drive code is mA/2 - 1, so 6 mA is code 2; the pull names are the hardware's own order. */
#define DAGU_TOUCH_DRIVE_6MA QCOM_TLMM_DRV_6MA
#define DAGU_TOUCH_PULL_NONE QCOM_TLMM_PULL_NONE
/* MISO is an input (the controller drives it); MOSI, CLK and CS are outputs. */
#define DAGU_TOUCH_SPI_MISO 0u
#define DAGU_TOUCH_SPI_MOSI 1u
#define DAGU_TOUCH_SPI_CLK 2u
#define DAGU_TOUCH_SPI_CS_GPIO 3u

/* ---- Interrupt and reset lines ---- */
#define DAGU_TOUCH_IRQ_GPIO 39u          /* TLMM south, active low (open-drain, pulled up) */
#define DAGU_TOUCH_IRQ_TILE QCOM_TLMM_SOUTH
#define DAGU_TOUCH_RST_GPIO 100u         /* TLMM north, active low */
#define DAGU_TOUCH_RST_TILE QCOM_TLMM_NORTH
#define DAGU_TOUCH_GPIO_FUNC_GPIO 0u     /* a plain GPIO: function slot 0 */
/* D6-2: 3 is PULL_UP on this controller. 2 is KEEPER (it holds the last driven level), which on
 * an undriven reset line reads as "never released from reset". */
#define DAGU_TOUCH_PULL_UP QCOM_TLMM_PULL_UP

/* ---- Panel geometry, as the controller reports it ---- */
#define DAGU_TOUCH_PANEL_W ((UINT32)1600u)
#define DAGU_TOUCH_PANEL_H ((UINT32)2560u)
#define DAGU_TOUCH_RATIO ((UINT32)8u)
#define DAGU_TOUCH_MAX_X (DAGU_TOUCH_PANEL_W * DAGU_TOUCH_RATIO)   /* 12800 raw units */
#define DAGU_TOUCH_MAX_Y (DAGU_TOUCH_PANEL_H * DAGU_TOUCH_RATIO)   /* 20480 raw units */

#endif /* DAGU_TOUCH_BOARD_H */

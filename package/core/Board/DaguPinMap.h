/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona") authoritative board pin truth table.
 *
 * Equivalent of dagu-sm8250.dtsi pinctrl wiring: every main TLMM pad (0x0F000000, WEST / SOUTH /
 * NORTH tiles) and every active LPASS LPI TLMM pad (0x033C0000) owned by a dagu driver lives here
 * once so pin collisions, wrong tiles, or pull-encoding typos (D6-2: PULL_UP == 3u, not 2u) are
 * caught at host-test time rather than on silicon.
 *
 * Provenance (every row verified directly against live driver code + stock fdt.dts + pinctrl-kona.c):
 *   - Backlight: package/Backlight/DualKtz8866.cpp (WEST GPIO 139 HWEN),
 *                fdt.dts:16734-16810 + pinctrl-kona.c:1537-1539,1668-1670
 *                (SOUTH GPIO 125/126 qup9 = Wrap1 SE1, SOUTH GPIO 60/61 qup11 = Wrap1 SE3)
 *   - Touch:     package/drivers/Touch/DaguTouchBoard.h + DaguTouchRuntime.cpp
 *                (NORTH GPIO 8..11 qup4 SPI, SOUTH GPIO 39 IRQ, NORTH GPIO 100 RST PULL_UP=3u)
 *   - Hall:      package/drivers/Sensors/qcom/hall/DaguHallCore.h + DaguHall.cpp
 *                (NORTH GPIO 110 lid, NORTH GPIO 121 tablet, PULL_UP=3u, OE=0)
 *   - FuelGauge: package/drivers/Power/battery/fuel/DaguFuelGauge.cpp
 *                (SOUTH GPIO 36/37 qup13 master, NORTH GPIO 28/29 qup0 slave)
 *   - Audio:     package/drivers/Audio/amp/DaguAudioAmpProbe.cpp
 *                (NORTH GPIO 4/5 qup1, NORTH GPIO 119/120 qup3, resets N6/S62/N78/W144),
 *                package/drivers/Audio/dsp/DaguAudioStream.cpp + DaguAudioTone.cpp
 *                (WEST GPIO 133/134/135 func 1 + 137 func 3 Tertiary TDM),
 *                package/drivers/Audio/dsp/DaguSwrWcd.cpp + board/DaguAudioBoard.h
 *                (SOUTH GPIO 32 WCD938x reset; LPI TLMM GPIO 0/1/2 TX SoundWire)
 *   - Bluetooth: package/drivers/Bluetooth/DaguBtCore.h + DaguBtProbe.cpp
 *                (NORTH GPIO 16/17/18/19 qup6 CTS/RTS/TX/RX, NORTH GPIO 21 reset, NORTH GPIO 124 sw_ctrl)
 *   - Wi-Fi:     package/drivers/Wifi/DaguWifiBoard.h
 *                (NORTH GPIO 79 PERST#, NORTH GPIO 80 CLKREQ#, NORTH GPIO 81 WAKE#, NORTH GPIO 20 WLAN_EN)
 *
 * Pure header-only C++20 / C11-compatible data tables: types.h widths only, zero static
 * constructors, zero MMIO, zero IOKit.
 */
#pragma once
#ifndef DAGU_BOARD_PIN_MAP_H
#define DAGU_BOARD_PIN_MAP_H

#include "types.h"
#include "soc/Qcom/pinctrl/QcomTlmm.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#if defined(__cplusplus) && (__cplusplus >= 201703L)
#define DAGU_BOARD_PIN_CONSTEXPR inline constexpr
#elif defined(__cplusplus)
#define DAGU_BOARD_PIN_CONSTEXPR static constexpr
#elif defined(__GNUC__) || defined(__clang__)
#define DAGU_BOARD_PIN_CONSTEXPR static const __attribute__((unused))
#else
#define DAGU_BOARD_PIN_CONSTEXPR static const
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================================
 * 1. SM8250 ("kona") Main TLMM & LPASS LPI TLMM Controller Bounds
 * ============================================================================================ */

#define DAGU_BOARD_PIN_TLMM_BASE        QCOM_TLMM_BASE
#define DAGU_BOARD_PIN_TLMM_SIZE        QCOM_TLMM_SIZE
#define DAGU_BOARD_PIN_TLMM_GPIO_COUNT  ((UINT32)180u) /* SM8250 kona: GPIO 0..179 */

/* Separate LPASS LPI pinctrl block (fdt.dts:35036 lpi_pinctrl@33c0000, DaguAudioBoard.h:90-92). */
#define DAGU_BOARD_LPI_TLMM_BASE        0x033C0000ULL
#define DAGU_BOARD_LPI_TLMM_SIZE        ((UINT32)0x0000E000u) /* 14 LPI GPIOs x 0x1000 stride */
#define DAGU_BOARD_LPI_TLMM_STRIDE      ((UINT32)0x00001000u)
#define DAGU_BOARD_LPI_TLMM_GPIO_COUNT  ((UINT32)14u)
#define DAGU_BOARD_LPI_SLEW_BASE        0x0355A000ULL         /* DaguSwrWcd.cpp:246 */
#define DAGU_BOARD_LPI_SLEW_SIZE        ((UINT32)0x00001000u)

/* ============================================================================================
 * 2. Named Board Pin Constants (Main TLMM, 0x0F000000)
 * ============================================================================================ */

/* ---- Backlight: Dual KTZ8866 (DualKtz8866.cpp + fdt.dts:16734-16810) ---- */
#define DAGU_BOARD_PIN_BL_HWEN_TILE         QCOM_TLMM_WEST
#define DAGU_BOARD_PIN_BL_HWEN_GPIO         ((UINT32)139u)
#define DAGU_BOARD_PIN_BL_SE9_I2C_TILE      QCOM_TLMM_SOUTH
#define DAGU_BOARD_PIN_BL_SE9_I2C_SDA_GPIO  ((UINT32)125u) /* qup9 func 1, i2c@a84000 (KTZ8866 B) */
#define DAGU_BOARD_PIN_BL_SE9_I2C_SCL_GPIO  ((UINT32)126u)
#define DAGU_BOARD_PIN_BL_SE9_I2C_FUNC      ((UINT32)1u)
#define DAGU_BOARD_PIN_BL_SE11_I2C_TILE     QCOM_TLMM_SOUTH
#define DAGU_BOARD_PIN_BL_SE11_I2C_SDA_GPIO ((UINT32)60u)  /* qup11 func 1, i2c@a8c000 (KTZ8866 A) */
#define DAGU_BOARD_PIN_BL_SE11_I2C_SCL_GPIO ((UINT32)61u)
#define DAGU_BOARD_PIN_BL_SE11_I2C_FUNC     ((UINT32)1u)

/* ---- Touch: Himax HX83121A on Wrap0 SE4 SPI (DaguTouchBoard.h + DaguTouchRuntime.cpp) ---- */
#define DAGU_BOARD_PIN_TOUCH_SPI_TILE       QCOM_TLMM_NORTH
#define DAGU_BOARD_PIN_TOUCH_SPI_MISO_GPIO  ((UINT32)8u)
#define DAGU_BOARD_PIN_TOUCH_SPI_MOSI_GPIO  ((UINT32)9u)
#define DAGU_BOARD_PIN_TOUCH_SPI_CLK_GPIO   ((UINT32)10u)
#define DAGU_BOARD_PIN_TOUCH_SPI_CS_GPIO    ((UINT32)11u)
#define DAGU_BOARD_PIN_TOUCH_SPI_FUNC       ((UINT32)1u)   /* qup4 */
#define DAGU_BOARD_PIN_TOUCH_IRQ_TILE       QCOM_TLMM_SOUTH
#define DAGU_BOARD_PIN_TOUCH_IRQ_GPIO       ((UINT32)39u)
#define DAGU_BOARD_PIN_TOUCH_RST_TILE       QCOM_TLMM_NORTH
#define DAGU_BOARD_PIN_TOUCH_RST_GPIO       ((UINT32)100u)
#define DAGU_BOARD_PIN_TOUCH_RST_PULL       QCOM_TLMM_PULL_UP /* 3u (bug D6-2: NOT 2u keeper!) */

/* ---- Sensors: Hall Clamshell Switches (DaguHallCore.h + DaguHall.cpp) ---- */
#define DAGU_BOARD_PIN_HALL_LID_TILE        QCOM_TLMM_NORTH
#define DAGU_BOARD_PIN_HALL_LID_GPIO        ((UINT32)110u) /* shared w/ NFC: OE MUST stay FALSE */
#define DAGU_BOARD_PIN_HALL_TABLET_TILE     QCOM_TLMM_NORTH
#define DAGU_BOARD_PIN_HALL_TABLET_GPIO     ((UINT32)121u)

/* ---- Sensors: Dual BQ27Z561 Fuel Gauges (DaguFuelGauge.cpp) ---- */
#define DAGU_BOARD_PIN_FG_MASTER_TILE       QCOM_TLMM_SOUTH
#define DAGU_BOARD_PIN_FG_MASTER_SCL_GPIO   ((UINT32)36u)  /* Wrap1 SE13 (i2c@a94000), qup13 func 1 */
#define DAGU_BOARD_PIN_FG_MASTER_SDA_GPIO   ((UINT32)37u)
#define DAGU_BOARD_PIN_FG_SLAVE_TILE        QCOM_TLMM_NORTH
#define DAGU_BOARD_PIN_FG_SLAVE_SCL_GPIO    ((UINT32)28u)  /* Wrap0 SE0 (i2c@980000), qup0 func 1 */
#define DAGU_BOARD_PIN_FG_SLAVE_SDA_GPIO    ((UINT32)29u)
#define DAGU_BOARD_PIN_FG_QUP_FUNC          ((UINT32)1u)

/* ---- Audio: 4x CS35L41 I2C & Resets + Tertiary TDM + WCD938x Reset ---- */
#define DAGU_BOARD_PIN_AUDIO_SE1_TILE       QCOM_TLMM_NORTH
#define DAGU_BOARD_PIN_AUDIO_SE1_SDA_GPIO   ((UINT32)4u)   /* Wrap0 SE1 (i2c@984000), qup1 func 1 */
#define DAGU_BOARD_PIN_AUDIO_SE1_SCL_GPIO   ((UINT32)5u)
#define DAGU_BOARD_PIN_AUDIO_SE3_TILE       QCOM_TLMM_NORTH
#define DAGU_BOARD_PIN_AUDIO_SE3_SDA_GPIO   ((UINT32)119u) /* Wrap0 SE3 (i2c@98c000), qup3 func 1 */
#define DAGU_BOARD_PIN_AUDIO_SE3_SCL_GPIO   ((UINT32)120u)
#define DAGU_BOARD_PIN_AUDIO_QUP_FUNC       ((UINT32)1u)

#define DAGU_BOARD_PIN_AUDIO_AMP_BR_RST_TILE QCOM_TLMM_NORTH
#define DAGU_BOARD_PIN_AUDIO_AMP_BR_RST_GPIO ((UINT32)6u)
#define DAGU_BOARD_PIN_AUDIO_AMP_BL_RST_TILE QCOM_TLMM_SOUTH
#define DAGU_BOARD_PIN_AUDIO_AMP_BL_RST_GPIO ((UINT32)62u)
#define DAGU_BOARD_PIN_AUDIO_AMP_TL_RST_TILE QCOM_TLMM_NORTH
#define DAGU_BOARD_PIN_AUDIO_AMP_TL_RST_GPIO ((UINT32)78u)
#define DAGU_BOARD_PIN_AUDIO_AMP_TR_RST_TILE QCOM_TLMM_WEST
#define DAGU_BOARD_PIN_AUDIO_AMP_TR_RST_GPIO ((UINT32)144u)

#define DAGU_BOARD_PIN_AUDIO_TDM_TILE       QCOM_TLMM_WEST
#define DAGU_BOARD_PIN_AUDIO_TDM_SCK_GPIO   ((UINT32)133u) /* mi2s2_sck, func 1 */
#define DAGU_BOARD_PIN_AUDIO_TDM_DATA0_GPIO ((UINT32)134u) /* mi2s2_data0, func 1 */
#define DAGU_BOARD_PIN_AUDIO_TDM_WS_GPIO    ((UINT32)135u) /* mi2s2_ws, func 1 */
#define DAGU_BOARD_PIN_AUDIO_TDM_DATA1_GPIO ((UINT32)137u) /* mi2s2_data1, func 3 (NOT 1!) */
#define DAGU_BOARD_PIN_AUDIO_TDM_FUNC_STD   ((UINT32)1u)
#define DAGU_BOARD_PIN_AUDIO_TDM_FUNC_DATA1 ((UINT32)3u)

#define DAGU_BOARD_PIN_AUDIO_WCD_RST_TILE   QCOM_TLMM_SOUTH
#define DAGU_BOARD_PIN_AUDIO_WCD_RST_GPIO   ((UINT32)32u)  /* plain GPIO func 0 (DT alt func 2), 16 mA */
#define DAGU_BOARD_PIN_AUDIO_WCD_RST_DT_ALT ((UINT32)2u)

/* ---- Audio LPI TLMM (0x033C0000): TX SoundWire + Bolero DMIC Reference Constants ---- */
#define DAGU_BOARD_LPI_PIN_SWR_TX_CLK       ((UINT32)0u)   /* func 1, bias-disable, 2 mA, OE=0 -> 0x0004 */
#define DAGU_BOARD_LPI_PIN_SWR_TX_DATA1     ((UINT32)1u)   /* func 1, bus-hold(2), 2 mA, OE=0 -> 0x0006 */
#define DAGU_BOARD_LPI_PIN_SWR_TX_DATA2     ((UINT32)2u)   /* func 1, bus-hold(2), 2 mA, OE=0 -> 0x0006 */
#define DAGU_BOARD_LPI_SLEW_SWR_TX_CLK      ((UINT32)0x01u)
#define DAGU_BOARD_LPI_SLEW_SWR_TX_DATA1    ((UINT32)0x04u)
#define DAGU_BOARD_LPI_SLEW_SWR_TX_DATA2    ((UINT32)0x10u)
/* Bolero DMIC LPI pins (DaguAudioBoard.h:98-101; copper unpopulated on dagu, WCD938x analog used). */
#define DAGU_BOARD_LPI_PIN_DMIC01_CLK       ((UINT32)6u)
#define DAGU_BOARD_LPI_PIN_DMIC01_DATA      ((UINT32)7u)
#define DAGU_BOARD_LPI_PIN_DMIC23_CLK       ((UINT32)8u)
#define DAGU_BOARD_LPI_PIN_DMIC23_DATA      ((UINT32)9u)

/* ---- Bluetooth: QCA6390 on Wrap0 SE6 UART (DaguBtCore.h + DaguBtProbe.cpp) ---- */
#define DAGU_BOARD_PIN_BT_TILE              QCOM_TLMM_NORTH
#define DAGU_BOARD_PIN_BT_UART_CTS_GPIO     ((UINT32)16u)  /* qup6 func 1, pull-down */
#define DAGU_BOARD_PIN_BT_UART_RTS_GPIO     ((UINT32)17u)  /* qup6 func 1, no-pull */
#define DAGU_BOARD_PIN_BT_UART_TX_GPIO      ((UINT32)18u)  /* qup6 func 1, no-pull */
#define DAGU_BOARD_PIN_BT_UART_RX_GPIO      ((UINT32)19u)  /* qup6 func 1, pull-up */
#define DAGU_BOARD_PIN_BT_UART_FUNC         ((UINT32)1u)   /* qup6 */
#define DAGU_BOARD_PIN_BT_RESET_GPIO        ((UINT32)21u)  /* GPIO func 0, output */
#define DAGU_BOARD_PIN_BT_SW_CTRL_GPIO      ((UINT32)124u) /* GPIO func 0, input strap */

/* ---- Wi-Fi / PCIe0: QCA6390 (DaguWifiBoard.h:170-208) ---- */
#define DAGU_BOARD_PIN_WIFI_TILE            QCOM_TLMM_NORTH
#define DAGU_BOARD_PIN_WIFI_WLAN_EN_GPIO    ((UINT32)20u)  /* GPIO func 0, pull-up, 16 mA, OE=1 (0x3C3) */
#define DAGU_BOARD_PIN_WIFI_PERST_GPIO      ((UINT32)79u)  /* GPIO func 0, pull-down, 2 mA, OE=1 (0x201) */
#define DAGU_BOARD_PIN_WIFI_CLKREQ_GPIO     ((UINT32)80u)  /* pci_e0 func 1, pull-up, 2 mA, OE=0 (0x007) */
#define DAGU_BOARD_PIN_WIFI_WAKE_GPIO       ((UINT32)81u)  /* GPIO func 0, pull-up, 2 mA, OE=0 (0x003) */
#define DAGU_BOARD_PIN_WIFI_CLKREQ_FUNC     ((UINT32)1u)   /* pci_e0 */

/* ============================================================================================
 * 3. Board Pin Truth Tables (Main TLMM + LPASS LPI TLMM)
 * ============================================================================================ */

typedef struct DaguBoardPin {
    const CHAR8 *name;
    const CHAR8 *subsystem;
    UINT32       tile;     /* QCOM_TLMM_WEST / QCOM_TLMM_SOUTH / QCOM_TLMM_NORTH */
    UINT32       gpio;     /* 0..179 on SM8250 */
    UINT32       func;     /* 0 = GPIO, 1..15 = pinctrl-kona.c mux slot */
    UINT32       pull;     /* QCOM_TLMM_PULL_NONE/DOWN/KEEPER/UP (3u) */
    UINT32       drive;    /* QCOM_TLMM_DRV_2MA..16MA */
    BOOL         isOutput; /* TLMM CTL bit 9 (OE) */
} DaguBoardPin;

#define DAGU_BOARD_PIN_COUNT 40u

DAGU_BOARD_PIN_CONSTEXPR DaguBoardPin kDaguBoardPins[DAGU_BOARD_PIN_COUNT] = {
    /* Backlight (5 pins) */
    { "bl_hwen", "backlight", QCOM_TLMM_WEST, 139u, 0u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_6MA,
      TRUE },
    { "bl_se9_i2c_sda", "backlight", QCOM_TLMM_SOUTH, 125u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, FALSE },
    { "bl_se9_i2c_scl", "backlight", QCOM_TLMM_SOUTH, 126u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, FALSE },
    { "bl_se11_i2c_sda", "backlight", QCOM_TLMM_SOUTH, 60u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, FALSE },
    { "bl_se11_i2c_scl", "backlight", QCOM_TLMM_SOUTH, 61u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, FALSE },

    /* Touch (6 pins) */
    { "touch_spi_miso", "touch", QCOM_TLMM_NORTH, 8u, 1u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_6MA,
      FALSE },
    { "touch_spi_mosi", "touch", QCOM_TLMM_NORTH, 9u, 1u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_6MA,
      FALSE },
    { "touch_spi_clk", "touch", QCOM_TLMM_NORTH, 10u, 1u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_6MA,
      FALSE },
    { "touch_spi_cs", "touch", QCOM_TLMM_NORTH, 11u, 1u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_6MA,
      FALSE },
    { "touch_irq", "touch", QCOM_TLMM_SOUTH, 39u, 0u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_6MA,
      FALSE },
    { "touch_rst", "touch", QCOM_TLMM_NORTH, 100u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_6MA, TRUE },

    /* Sensors: Hall switches (2 pins) */
    { "hall_lid", "sensors-hall", QCOM_TLMM_NORTH, 110u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA,
      FALSE },
    { "hall_tablet", "sensors-hall", QCOM_TLMM_NORTH, 121u, 0u, QCOM_TLMM_PULL_UP,
      QCOM_TLMM_DRV_2MA, FALSE },

    /* Sensors: Dual BQ27Z561 Fuel Gauges (4 pins) */
    { "fg_master_se13_scl", "sensors-fg", QCOM_TLMM_SOUTH, 36u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, FALSE },
    { "fg_master_se13_sda", "sensors-fg", QCOM_TLMM_SOUTH, 37u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, FALSE },
    { "fg_slave_se0_scl", "sensors-fg", QCOM_TLMM_NORTH, 28u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, FALSE },
    { "fg_slave_se0_sda", "sensors-fg", QCOM_TLMM_NORTH, 29u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, FALSE },

    /* Audio: 4x CS35L41 I2C + Resets + Tertiary TDM + WCD938x Reset (13 pins) */
    { "audio_se1_i2c_sda", "audio-amp", QCOM_TLMM_NORTH, 4u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, FALSE },
    { "audio_se1_i2c_scl", "audio-amp", QCOM_TLMM_NORTH, 5u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, FALSE },
    { "audio_se3_i2c_sda", "audio-amp", QCOM_TLMM_NORTH, 119u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, FALSE },
    { "audio_se3_i2c_scl", "audio-amp", QCOM_TLMM_NORTH, 120u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, FALSE },
    { "audio_amp_br_rst", "audio-amp", QCOM_TLMM_NORTH, 6u, 0u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, TRUE },
    { "audio_amp_bl_rst", "audio-amp", QCOM_TLMM_SOUTH, 62u, 0u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, TRUE },
    { "audio_amp_tl_rst", "audio-amp", QCOM_TLMM_NORTH, 78u, 0u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, TRUE },
    { "audio_amp_tr_rst", "audio-amp", QCOM_TLMM_WEST, 144u, 0u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_2MA, TRUE },
    { "audio_tdm_sck", "audio-tdm", QCOM_TLMM_WEST, 133u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_8MA, TRUE },
    { "audio_tdm_data0", "audio-tdm", QCOM_TLMM_WEST, 134u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_8MA, TRUE },
    { "audio_tdm_ws", "audio-tdm", QCOM_TLMM_WEST, 135u, 1u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_8MA, TRUE },
    { "audio_tdm_data1", "audio-tdm", QCOM_TLMM_WEST, 137u, 3u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_8MA, TRUE },
    { "audio_wcd_rst", "audio-wcd", QCOM_TLMM_SOUTH, 32u, 0u, QCOM_TLMM_PULL_NONE,
      QCOM_TLMM_DRV_16MA, TRUE },

    /* Bluetooth: QCA6390 on Wrap0 SE6 UART (6 pins) */
    { "bt_uart_cts", "bluetooth", QCOM_TLMM_NORTH, 16u, 1u, QCOM_TLMM_PULL_DOWN, QCOM_TLMM_DRV_2MA,
      FALSE },
    { "bt_uart_rts", "bluetooth", QCOM_TLMM_NORTH, 17u, 1u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_2MA,
      FALSE },
    { "bt_uart_tx", "bluetooth", QCOM_TLMM_NORTH, 18u, 1u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_2MA,
      FALSE },
    { "bt_uart_rx", "bluetooth", QCOM_TLMM_NORTH, 19u, 1u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA,
      FALSE },
    { "bt_reset", "bluetooth", QCOM_TLMM_NORTH, 21u, 0u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_2MA,
      TRUE },
    { "bt_sw_ctrl", "bluetooth", QCOM_TLMM_NORTH, 124u, 0u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_2MA,
      FALSE },

    /* Wi-Fi / PCIe0: QCA6390 (4 pins) */
    { "wifi_pcie0_perst", "wifi", QCOM_TLMM_NORTH, 79u, 0u, QCOM_TLMM_PULL_DOWN, QCOM_TLMM_DRV_2MA,
      TRUE },
    { "wifi_pcie0_clkreq", "wifi", QCOM_TLMM_NORTH, 80u, 1u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA,
      FALSE },
    { "wifi_pcie0_wake", "wifi", QCOM_TLMM_NORTH, 81u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_2MA,
      FALSE },
    { "wifi_wlan_en", "wifi", QCOM_TLMM_NORTH, 20u, 0u, QCOM_TLMM_PULL_UP, QCOM_TLMM_DRV_16MA,
      TRUE },
};

/* Active LPASS LPI TLMM pins (separate controller at 0x033C0000, NOT main TLMM). */
typedef struct DaguBoardLpiPin {
    const CHAR8 *name;
    const CHAR8 *subsystem;
    UINT32       lpiGpio;  /* 0..13 inside lpi_pinctrl@33c0000 */
    UINT32       func;     /* LPI mux slot */
    UINT32       pull;     /* 0 = bias-disable, 2 = bias-bus-hold */
    UINT32       drive;    /* 0 = 2 mA (mA/2 - 1) */
    BOOL         isOutput; /* OE must stay FALSE on bidirectional SWR PHY pads */
    UINT32       ctlWord;  /* exact LPI CTL word written by DaguSwrWcd.cpp */
    UINT32       slewBit;  /* bit in 0x0355A000 slew-rate register */
} DaguBoardLpiPin;

#define DAGU_BOARD_LPI_PIN_COUNT 3u

DAGU_BOARD_PIN_CONSTEXPR DaguBoardLpiPin kDaguLpiPins[DAGU_BOARD_LPI_PIN_COUNT] = {
    { "audio_swr_tx_clk", "audio-wcd", 0u, 1u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_2MA, FALSE,
      0x0004u, DAGU_BOARD_LPI_SLEW_SWR_TX_CLK },
    { "audio_swr_tx_data1", "audio-wcd", 1u, 1u, QCOM_TLMM_PULL_KEEPER, QCOM_TLMM_DRV_2MA, FALSE,
      0x0006u, DAGU_BOARD_LPI_SLEW_SWR_TX_DATA1 },
    { "audio_swr_tx_data2", "audio-wcd", 2u, 1u, QCOM_TLMM_PULL_KEEPER, QCOM_TLMM_DRV_2MA, FALSE,
      0x0006u, DAGU_BOARD_LPI_SLEW_SWR_TX_DATA2 },
};

/* ============================================================================================
 * 4. Pure Helpers
 * ============================================================================================ */

static inline QCOM_TLMM_CONSTEXPR UINT32 daguBoardPinCtl(const DaguBoardPin *pin)
{
    return qcomTlmmEncodeCtl(pin->func, pin->pull, pin->drive, pin->isOutput);
}

static inline QCOM_TLMM_CONSTEXPR UINT64 daguBoardPinPhys(const DaguBoardPin *pin)
{
    return QCOM_TLMM_BASE + (UINT64)pin->tile + (UINT64)pin->gpio * (UINT64)QCOM_TLMM_STRIDE;
}

static inline QCOM_TLMM_CONSTEXPR UINT64 daguBoardLpiPinPhys(UINT32 lpiGpio)
{
    return DAGU_BOARD_LPI_TLMM_BASE + (UINT64)lpiGpio * (UINT64)DAGU_BOARD_LPI_TLMM_STRIDE;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DAGU_BOARD_PIN_MAP_H */

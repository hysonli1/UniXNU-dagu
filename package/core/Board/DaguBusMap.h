/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona") authoritative board bus & QUPv3 SE truth table.
 *
 * Equivalent of dagu-sm8250.dtsi QUPv3 / PCIe0 / SoundWire bus wiring: every active QUPv3 serial
 * engine (base address, 16 KiB window, GCC 0x52008 vote bit, GIC SPI, protocol), every I2C slave
 * device on those engines, the Touch SPI and Bluetooth UART wire configs, plus PCIe0 and swr2
 * register windows live here once.
 *
 * Provenance (verified directly against live drivers + KonaClkTable.h + stock fdt.dts):
 *   - QUPv3 wrappers: fdt.dts:32860-32865 (wrap0 @ 0x9c0000, SE0 @ 0x980000),
 *                     fdt.dts:33397-33402 (wrap1 @ 0xac0000, SE8 @ 0xa80000)
 *   - Wrap0 SE0  (0x00980000): package/drivers/Power/battery/fuel/DaguFuelGauge.cpp (BQ27Z561 slave @ 0x55)
 *   - Wrap0 SE1  (0x00984000): package/drivers/Audio/amp/DaguAudioAmpProbe.cpp (CS35L41 BR 0x40, BL 0x41)
 *   - Wrap0 SE3  (0x0098C000): package/drivers/Audio/amp/DaguAudioAmpProbe.cpp (CS35L41 TL 0x41, TR 0x43)
 *   - Wrap0 SE4  (0x00990000): package/drivers/Touch/DaguTouchBoard.h (Himax HX83121A SPI 4 MHz, mode 3)
 *   - Wrap0 SE6  (0x00998000): package/drivers/Bluetooth/DaguBtCore.h (QCA6390 H4 UART; confirmed live on
 *                              silicon U2: se6=0x998000 fw=0x00000203 protocol=2, SPI 607 / INTID 639)
 *   - Wrap1 SE1  (0x00A84000, global SE9):  package/Backlight/DualKtz8866.cpp (KTZ8866 B @ 0x11)
 *   - Wrap1 SE3  (0x00A8C000, global SE11): package/Backlight/DualKtz8866.cpp (KTZ8866 A @ 0x11)
 *   - Wrap1 SE5  (0x00A94000, global SE13): package/drivers/Power/battery/fuel/DaguFuelGauge.cpp (BQ27Z561 master @ 0x55)
 *   - PCIe0:     package/drivers/Wifi/DaguWifiBoard.h (PARF/PHY/DBI/ELBI/ATU/CFG/MEM + QCOM_GCC_VOTE_PCIE0_ALL)
 *   - SoundWire: package/drivers/Audio/dsp/DaguSwrWcd.cpp + board/DaguAudioBoard.h (swr2 @ 0x03230000)
 *
 * Pure header-only C++20 / C11-compatible data tables: types.h widths only, zero static
 * constructors, zero MMIO, zero IOKit.
 */
#pragma once
#ifndef DAGU_BOARD_BUS_MAP_H
#define DAGU_BOARD_BUS_MAP_H

#include "types.h"
#include "soc/Qcom/clk/KonaClkTable.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

#if defined(__cplusplus) && (__cplusplus >= 201703L)
#define DAGU_BOARD_BUS_CONSTEXPR inline constexpr
#elif defined(__cplusplus)
#define DAGU_BOARD_BUS_CONSTEXPR static constexpr
#elif defined(__GNUC__) || defined(__clang__)
#define DAGU_BOARD_BUS_CONSTEXPR static const __attribute__((unused))
#else
#define DAGU_BOARD_BUS_CONSTEXPR static const
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================================
 * 1. QUPv3 Wrapper & Serial Engine Geometry (SM8250 "kona")
 * ============================================================================================ */

#define DAGU_BOARD_BUS_QUP_SE_SIZE          ((UINT32)0x00004000u) /* 16 KiB per SE */
#define DAGU_BOARD_BUS_QUP_SE_STRIDE        0x00004000ULL
#define DAGU_BOARD_BUS_QUP_WRAP_SIZE        ((UINT32)0x00002000u) /* 8 KiB wrapper common block */
#define DAGU_BOARD_BUS_QUP_SE_PER_WRAP      ((UINT32)8u)

#define DAGU_BOARD_BUS_QUP_WRAP0_BASE       0x009C0000ULL         /* fdt.dts:32860 qupv3_0 */
#define DAGU_BOARD_BUS_QUP_WRAP0_SE0_BASE   0x00980000ULL
#define DAGU_BOARD_BUS_QUP_WRAP1_BASE       0x00AC0000ULL         /* fdt.dts:33397 qupv3_1 */
#define DAGU_BOARD_BUS_QUP_WRAP1_SE0_BASE   0x00A80000ULL

/* Active QUPv3 SE physical bases (all 8 strictly disjoint 16 KiB windows). */
#define DAGU_BOARD_BUS_FG_SLAVE_SE_BASE     0x00980000ULL /* Wrap0 SE0  / qupv3_se0_i2c */
#define DAGU_BOARD_BUS_AUDIO_BUS0_SE_BASE   0x00984000ULL /* Wrap0 SE1  / qupv3_se1_i2c */
#define DAGU_BOARD_BUS_AUDIO_BUS1_SE_BASE   0x0098C000ULL /* Wrap0 SE3  / qupv3_se3_i2c */
#define DAGU_BOARD_BUS_TOUCH_SE_BASE        0x00990000ULL /* Wrap0 SE4  / qupv3_se4_spi */
#define DAGU_BOARD_BUS_BT_SE_BASE           0x00998000ULL /* Wrap0 SE6  / qupv3_se6_4uart */
#define DAGU_BOARD_BUS_BL_CHIP_B_SE_BASE    0x00A84000ULL /* Wrap1 SE1  / qupv3_se9_i2c */
#define DAGU_BOARD_BUS_BL_CHIP_A_SE_BASE    0x00A8C000ULL /* Wrap1 SE3  / qupv3_se11_i2c */
#define DAGU_BOARD_BUS_FG_MASTER_SE_BASE    0x00A94000ULL /* Wrap1 SE5  / qupv3_se13_i2c */

/* Combined GCC 0x52008 vote masks per subsystem (all derived from KonaClkTable.h). */
#define DAGU_BOARD_BUS_GCC_VOTE_REG         QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE
#define DAGU_BOARD_BUS_VOTE_BACKLIGHT                                                              \
    (QCOM_GCC_VOTE_WRAP1_FABRIC | QCOM_GCC_VOTE_WRAP1_S1 | QCOM_GCC_VOTE_WRAP1_S3)
#define DAGU_BOARD_BUS_VOTE_FUEL_GAUGE                                                             \
    (QCOM_GCC_VOTE_WRAP1_FABRIC | QCOM_GCC_VOTE_WRAP1_S5 | QCOM_GCC_VOTE_WRAP0_FABRIC |            \
     QCOM_GCC_VOTE_WRAP0_S0)
#define DAGU_BOARD_BUS_VOTE_AUDIO_AMP                                                              \
    (QCOM_GCC_VOTE_WRAP0_FABRIC | QCOM_GCC_VOTE_WRAP0_S1 | QCOM_GCC_VOTE_WRAP0_S3)
#define DAGU_BOARD_BUS_VOTE_TOUCH           (QCOM_GCC_VOTE_WRAP0_FABRIC | QCOM_GCC_VOTE_WRAP0_S4)
#define DAGU_BOARD_BUS_VOTE_BT              (QCOM_GCC_VOTE_WRAP0_FABRIC | QCOM_GCC_VOTE_WRAP0_S6)
#define DAGU_BOARD_BUS_VOTE_PCIE0           QCOM_GCC_VOTE_PCIE0_ALL

/* I2C slave addresses (7-bit). */
#define DAGU_BOARD_I2C_ADDR_KTZ8866         ((UINT8)0x11u) /* both chip A (SE11) and chip B (SE9) */
#define DAGU_BOARD_I2C_ADDR_BQ27Z561        ((UINT8)0x55u) /* both master (SE13) and slave (SE0) */
#define DAGU_BOARD_I2C_ADDR_CS35L41_BR      ((UINT8)0x40u) /* Wrap0 SE1 */
#define DAGU_BOARD_I2C_ADDR_CS35L41_BL      ((UINT8)0x41u) /* Wrap0 SE1 */
#define DAGU_BOARD_I2C_ADDR_CS35L41_TL      ((UINT8)0x41u) /* Wrap0 SE3 */
#define DAGU_BOARD_I2C_ADDR_CS35L41_TR      ((UINT8)0x43u) /* Wrap0 SE3 */

/* Default GENI I2C fallback frequency. */
#define DAGU_BOARD_I2C_FAST_HZ              ((UINT32)400000u)

/* ============================================================================================
 * 2. Active QUPv3 Serial Engine Table (8 Active Engines)
 * ============================================================================================ */

typedef enum DaguBoardBusProto {
    DAGU_BOARD_BUS_PROTO_I2C = 1u,
    DAGU_BOARD_BUS_PROTO_SPI = 2u,
    DAGU_BOARD_BUS_PROTO_UART = 3u,
} DaguBoardBusProto;

typedef struct DaguBoardQupSe {
    const CHAR8      *name;          /* DT node label */
    const CHAR8      *owner;         /* driver subsystem owning this SE */
    UINT32            wrapper;       /* 0 or 1 */
    UINT32            seIndex;       /* 0..7 within wrapper */
    UINT32            globalSe;      /* wrapper * 8 + seIndex */
    DaguBoardBusProto protocol;      /* I2C / SPI / UART */
    UINT64            base;          /* SE register base */
    UINT32            size;          /* 0x4000 (16 KiB) */
    UINT64            wrapperBase;   /* QUP wrapper common block base */
    UINT32            gccVoteReg;    /* QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE (0x52008) */
    UINT32            gccFabricVote; /* QCOM_GCC_VOTE_WRAP{0,1}_FABRIC */
    UINT32            gccSeVote;     /* QCOM_GCC_VOTE_WRAP{0,1}_S{n} */
    UINT32            gccHaltReg;    /* GCC CBCR halt_reg offset (0 if not directly polled) */
    UINT32            gccRcgCmdReg;  /* GCC RCG cmd_rcgr offset (0 if bootloader-clocked) */
    UINT32            gicSpi;        /* GIC SPI number (INTID = 32 + gicSpi) */
    UINT32            busHz;         /* I2C Hz / SPI max Hz / UART initial baud */
} DaguBoardQupSe;

#define DAGU_BOARD_QUP_SE_COUNT 8u

DAGU_BOARD_BUS_CONSTEXPR DaguBoardQupSe kDaguBoardQupSe[DAGU_BOARD_QUP_SE_COUNT] = {
    { "qupv3_se0_i2c", "sensors-fg-slave", 0u, 0u, 0u, DAGU_BOARD_BUS_PROTO_I2C,
      DAGU_BOARD_BUS_FG_SLAVE_SE_BASE, DAGU_BOARD_BUS_QUP_SE_SIZE, DAGU_BOARD_BUS_QUP_WRAP0_BASE,
      QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_WRAP0_FABRIC, QCOM_GCC_VOTE_WRAP0_S0, 0u,
      0u, 0x259u, DAGU_BOARD_I2C_FAST_HZ },
    { "qupv3_se1_i2c", "audio-amp-bus0", 0u, 1u, 1u, DAGU_BOARD_BUS_PROTO_I2C,
      DAGU_BOARD_BUS_AUDIO_BUS0_SE_BASE, DAGU_BOARD_BUS_QUP_SE_SIZE, DAGU_BOARD_BUS_QUP_WRAP0_BASE,
      QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_WRAP0_FABRIC, QCOM_GCC_VOTE_WRAP0_S1, 0u,
      0u, 0x25Au, DAGU_BOARD_I2C_FAST_HZ },
    { "qupv3_se3_i2c", "audio-amp-bus1", 0u, 3u, 3u, DAGU_BOARD_BUS_PROTO_I2C,
      DAGU_BOARD_BUS_AUDIO_BUS1_SE_BASE, DAGU_BOARD_BUS_QUP_SE_SIZE, DAGU_BOARD_BUS_QUP_WRAP0_BASE,
      QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_WRAP0_FABRIC, QCOM_GCC_VOTE_WRAP0_S3, 0u,
      0u, 0x25Cu, DAGU_BOARD_I2C_FAST_HZ },
    { "qupv3_se4_spi", "touch", 0u, 4u, 4u, DAGU_BOARD_BUS_PROTO_SPI, DAGU_BOARD_BUS_TOUCH_SE_BASE,
      DAGU_BOARD_BUS_QUP_SE_SIZE, DAGU_BOARD_BUS_QUP_WRAP0_BASE,
      QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_WRAP0_FABRIC, QCOM_GCC_VOTE_WRAP0_S4,
      QCOM_GCC_QUPV3_WRAP0_S4_HALT, 0u, 0x25Du, 4000000u },
    { "qupv3_se6_4uart", "bluetooth", 0u, 6u, 6u, DAGU_BOARD_BUS_PROTO_UART,
      DAGU_BOARD_BUS_BT_SE_BASE, DAGU_BOARD_BUS_QUP_SE_SIZE, DAGU_BOARD_BUS_QUP_WRAP0_BASE,
      QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_WRAP0_FABRIC, QCOM_GCC_VOTE_WRAP0_S6,
      QCOM_GCC_QUPV3_WRAP0_S6_HALT, 0x00017730u, 0x25Fu, 115200u },
    { "qupv3_se9_i2c", "backlight-b", 1u, 1u, 9u, DAGU_BOARD_BUS_PROTO_I2C,
      DAGU_BOARD_BUS_BL_CHIP_B_SE_BASE, DAGU_BOARD_BUS_QUP_SE_SIZE, DAGU_BOARD_BUS_QUP_WRAP1_BASE,
      QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_WRAP1_FABRIC, QCOM_GCC_VOTE_WRAP1_S1, 0u,
      0u, 0x162u, DAGU_BOARD_I2C_FAST_HZ },
    { "qupv3_se11_i2c", "backlight-a", 1u, 3u, 11u, DAGU_BOARD_BUS_PROTO_I2C,
      DAGU_BOARD_BUS_BL_CHIP_A_SE_BASE, DAGU_BOARD_BUS_QUP_SE_SIZE, DAGU_BOARD_BUS_QUP_WRAP1_BASE,
      QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_WRAP1_FABRIC, QCOM_GCC_VOTE_WRAP1_S3, 0u,
      0u, 0x164u, DAGU_BOARD_I2C_FAST_HZ },
    { "qupv3_se13_i2c", "sensors-fg-master", 1u, 5u, 13u, DAGU_BOARD_BUS_PROTO_I2C,
      DAGU_BOARD_BUS_FG_MASTER_SE_BASE, DAGU_BOARD_BUS_QUP_SE_SIZE, DAGU_BOARD_BUS_QUP_WRAP1_BASE,
      QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, QCOM_GCC_VOTE_WRAP1_FABRIC, QCOM_GCC_VOTE_WRAP1_S5,
      QCOM_GCC_QUPV3_WRAP1_S5_HALT, 0u, 0x166u, DAGU_BOARD_I2C_FAST_HZ },
};

/* ============================================================================================
 * 3. I2C Slave Device Table (8 Slaves Across 6 I2C Engines)
 * ============================================================================================ */

typedef struct DaguBoardI2cDevice {
    const CHAR8 *name;
    const CHAR8 *subsystem;
    UINT64       seBase;
    UINT32       globalSe;
    UINT8        addr7;
    UINT32       speedHz;
} DaguBoardI2cDevice;

#define DAGU_BOARD_I2C_DEVICE_COUNT 8u

DAGU_BOARD_BUS_CONSTEXPR DaguBoardI2cDevice kDaguBoardI2cDevices[DAGU_BOARD_I2C_DEVICE_COUNT] = {
    { "bq27z561_slave", "sensors-fg", DAGU_BOARD_BUS_FG_SLAVE_SE_BASE, 0u,
      DAGU_BOARD_I2C_ADDR_BQ27Z561, DAGU_BOARD_I2C_FAST_HZ },
    { "cs35l41_br", "audio-amp", DAGU_BOARD_BUS_AUDIO_BUS0_SE_BASE, 1u,
      DAGU_BOARD_I2C_ADDR_CS35L41_BR, DAGU_BOARD_I2C_FAST_HZ },
    { "cs35l41_bl", "audio-amp", DAGU_BOARD_BUS_AUDIO_BUS0_SE_BASE, 1u,
      DAGU_BOARD_I2C_ADDR_CS35L41_BL, DAGU_BOARD_I2C_FAST_HZ },
    { "cs35l41_tl", "audio-amp", DAGU_BOARD_BUS_AUDIO_BUS1_SE_BASE, 3u,
      DAGU_BOARD_I2C_ADDR_CS35L41_TL, DAGU_BOARD_I2C_FAST_HZ },
    { "cs35l41_tr", "audio-amp", DAGU_BOARD_BUS_AUDIO_BUS1_SE_BASE, 3u,
      DAGU_BOARD_I2C_ADDR_CS35L41_TR, DAGU_BOARD_I2C_FAST_HZ },
    { "ktz8866_b", "backlight", DAGU_BOARD_BUS_BL_CHIP_B_SE_BASE, 9u, DAGU_BOARD_I2C_ADDR_KTZ8866,
      DAGU_BOARD_I2C_FAST_HZ },
    { "ktz8866_a", "backlight", DAGU_BOARD_BUS_BL_CHIP_A_SE_BASE, 11u, DAGU_BOARD_I2C_ADDR_KTZ8866,
      DAGU_BOARD_I2C_FAST_HZ },
    { "bq27z561_master", "sensors-fg", DAGU_BOARD_BUS_FG_MASTER_SE_BASE, 13u,
      DAGU_BOARD_I2C_ADDR_BQ27Z561, DAGU_BOARD_I2C_FAST_HZ },
};

/* ============================================================================================
 * 4. SPI & UART Wire Configurations (Touch SE4 + Bluetooth SE6)
 * ============================================================================================ */

typedef struct DaguBoardSpiConfig {
    UINT64 seBase;
    UINT64 wrapperBase;
    UINT32 maxHz;
    UINT32 refClkHz;
    UINT32 mode; /* (CPOL << 1) | CPHA */
    UINT32 cpol;
    UINT32 cpha;
    UINT32 chipSelect;
    UINT32 bitsPerWord;
} DaguBoardSpiConfig;

DAGU_BOARD_BUS_CONSTEXPR DaguBoardSpiConfig kDaguTouchSpiConfig = {
    DAGU_BOARD_BUS_TOUCH_SE_BASE,
    DAGU_BOARD_BUS_QUP_WRAP0_BASE,
    4000000u,  /* DAGU_TOUCH_SPI_MAX_HZ */
    19200000u, /* GPLL0/XO SE ref clock */
    3u,        /* SPI_MODE_3: CPOL=1, CPHA=1 */
    1u,
    1u,
    0u,        /* CS 0 */
    8u,        /* 8 bits per word */
};

typedef struct DaguBoardUartConfig {
    UINT64 seBase;
    UINT32 gccRcgCmdReg;
    UINT32 gccHaltReg;
    UINT32 gicSpi;
    UINT32 gicIntid;
    UINT32 initBaud;
    UINT32 fastBaud;
    UINT32 oversampling;
    UINT32 initRcgHz;
    UINT32 initSerDiv;
} DaguBoardUartConfig;

DAGU_BOARD_BUS_CONSTEXPR DaguBoardUartConfig kDaguBtUartConfig = {
    DAGU_BOARD_BUS_BT_SE_BASE,
    0x00017730u, /* DAGU_BT_GCC_RCG_SE6 */
    QCOM_GCC_QUPV3_WRAP0_S6_HALT,
    607u,        /* GIC SPI 607 (0x25F) */
    639u,        /* INTID 32 + 607 */
    115200u,     /* Phase A initial baud */
    3200000u,    /* Phase B high-speed baud */
    16u,         /* QUPv3 2.5.0 half-sampling (16x) */
    7372800u,    /* 300 MHz * 384 / 15625 */
    4u,          /* 7372800 / (115200 * 16) = 4 -> S_CLK_CFG = 0x41 */
};

/* ============================================================================================
 * 5. Non-QUP Board Buses: PCIe0 (Wi-Fi QCA6390) & SoundWire (swr2 / WCD938x)
 * ============================================================================================ */

#define DAGU_BOARD_PCIE0_PARF_BASE          0x01C00000ULL
#define DAGU_BOARD_PCIE0_PARF_SIZE          ((UINT32)0x00003000u)
#define DAGU_BOARD_PCIE0_PHY_BASE           0x01C06000ULL
#define DAGU_BOARD_PCIE0_PHY_SIZE           ((UINT32)0x00001000u)
#define DAGU_BOARD_PCIE0_DBI_BASE           0x60000000ULL
#define DAGU_BOARD_PCIE0_DBI_SIZE           ((UINT32)0x00001000u)
#define DAGU_BOARD_PCIE0_ELBI_BASE          0x60000F20ULL
#define DAGU_BOARD_PCIE0_ELBI_SIZE          ((UINT32)0x000000A8u)
#define DAGU_BOARD_PCIE0_ATU_BASE           0x60001000ULL
#define DAGU_BOARD_PCIE0_ATU_SIZE           ((UINT32)0x00001000u)
#define DAGU_BOARD_PCIE0_CFG_BASE           0x60100000ULL
#define DAGU_BOARD_PCIE0_CFG_SIZE           ((UINT32)0x00100000u)
#define DAGU_BOARD_PCIE0_MEM_BASE           0x60300000ULL
#define DAGU_BOARD_PCIE0_MEM_SIZE           ((UINT32)0x03D00000u)
#define DAGU_BOARD_PCIE0_GDSCR              QCOM_GCC_GDSCR_PCIE_0

#define DAGU_BOARD_SWR2_BASE                0x03230000ULL /* swr2 SoundWire v1.5.1 TX master */
#define DAGU_BOARD_SWR2_SIZE                ((UINT32)0x00002000u)
#define DAGU_BOARD_SWR2_MCLK_HZ             ((UINT32)9600000u)
#define DAGU_BOARD_LPASS_TX_MACRO_BASE      0x03220000ULL
#define DAGU_BOARD_LPASS_TX_MACRO_SIZE      ((UINT32)0x00001000u)
#define DAGU_BOARD_LPASS_VA_MACRO_BASE      0x03370000ULL
#define DAGU_BOARD_LPASS_VA_MACRO_SIZE      ((UINT32)0x00001000u)

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DAGU_BOARD_BUS_MAP_H */

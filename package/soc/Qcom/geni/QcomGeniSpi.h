/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm GENI serial-engine SPI master, FIFO (PIO) mode. Register layout and sequences follow
 * the study of the Linux spi-geni-qcom / qcom-geni-se drivers (no code copied). No board
 * addresses, clocks or pins here.
 *
 * This is Touch/GeniSpi.{h,c} moved onto the shared QcomGeniSe core: the same five entry points
 * and the same internal sequence (info -> init -> setup -> set_clock -> transfer, with the PIO
 * and SE-DMA paths, the FIFO drain/fill helpers, the cancel/abort recovery and the register
 * snapshots a stuck transfer leaves behind), with the register window, the QUP bring-up, the
 * packing vectors and the doorbells taken from QcomGeniSe.h. Callers that only use
 * geni_spi_transfer() see identical behaviour.
 *
 * Adapted types: <stdint.h>/<stddef.h> replaced by package/core/Common/types.h
 * (UINT8/UINT32/UINT64/INT32/UINTN/VOID); the I/O callbacks are QcomGeniIo (VOID * context). */
#ifndef QCOM_GENI_SPI_H
#define QCOM_GENI_SPI_H
#include "types.h"
#include "QcomGeniSe.h"
#ifdef __cplusplus
extern "C" {
#endif

/* ---- SPI-specific registers (the SE window is shared with QcomGeniSe.h) ---- */
#define SE_SPI_CPHA 0x224
#define SE_SPI_LOOPBACK 0x22c
#define SE_SPI_CPOL 0x230
#define SE_SPI_DEMUX_OUTPUT_INV 0x24c
#define SE_SPI_DEMUX_SEL 0x250
#define SE_SPI_TRANS_CFG 0x25c
#define SE_SPI_WORD_LEN 0x268
/* ---- SE DMA channel registers (qcom-geni-se.c / geni-se.h) ---- */
#define SE_DMA_TX_PTR_L 0xc30
#define SE_DMA_TX_PTR_H 0xc34
#define SE_DMA_TX_ATTR 0xc38
#define SE_DMA_TX_LEN 0xc3c
#define SE_DMA_TX_IRQ_STAT 0xc40
#define SE_DMA_TX_IRQ_CLR 0xc44
#define SE_DMA_TX_IRQ_EN_SET 0xc4c
#define SE_DMA_TX_LEN_IN 0xc54
#define SE_DMA_TX_FSM_RST 0xc58
#define SE_DMA_RX_PTR_L 0xd30
#define SE_DMA_RX_PTR_H 0xd34
#define SE_DMA_RX_ATTR 0xd38
#define SE_DMA_RX_LEN 0xd3c
#define SE_DMA_RX_IRQ_STAT 0xd40
#define SE_DMA_RX_IRQ_CLR 0xd44
#define SE_DMA_RX_IRQ_EN_SET 0xd4c
#define SE_DMA_RX_LEN_IN 0xd54
#define SE_DMA_RX_FSM_RST 0xd58
/* SE_DMA_{TX,RX}_IRQ_STAT / _EN_SET fields. */
#define QCOM_GENI_DMA_DONE (1u << 0)
#define QCOM_GENI_DMA_EOT (1u << 1)
#define QCOM_GENI_DMA_AHB_ERR (1u << 2)
#define QCOM_GENI_DMA_RESET_DONE (1u << 3)
#define QCOM_GENI_DMA_TX_ATTR_EOT_BUF (1u << 0)
/* Wrapper register (offset from the QUP wrapper base): only the hardware version is read. */
#define QUPV3_HW_VER_REG 0x4

/* SPI-specific field values. */
#define QCOM_GENI_SER_CLK_EN (1u << 0)
#define QCOM_GENI_CLK_DIV_SHIFT 4
#define QCOM_GENI_CLK_DIV_MAX 0xfffu
#define QCOM_GENI_SPI_STATUS_M_ACTIVE (1u << 0)
#define QCOM_GENI_SPI_WORD_LEN_MIN 4
#define QCOM_GENI_SPI_CS_TOGGLE (1u << 1)
#define QCOM_GENI_SPI_CPHA_BIT (1u << 0)
#define QCOM_GENI_SPI_CPOL_BIT (1u << 2)
#define QCOM_GENI_SPI_LOOPBACK_ENABLE 1u
/* The faults this core treats as a failed transfer: command errors plus FIFO-interface errors. */
#define QCOM_GENI_SPI_M_ERRORS (QCOM_GENI_M_ERRORS | QCOM_GENI_M_FIFO_ERRORS)
/* SPI mode bits (spi_device.mode). */
#define QCOM_GENI_SPI_CPHA 0x01
#define QCOM_GENI_SPI_CPOL 0x02
#define QCOM_GENI_SPI_CS_HIGH 0x04
#define QCOM_GENI_SPI_LSB_FIRST 0x08
#define QCOM_GENI_SPI_LOOP 0x20
#define QCOM_GENI_SPI_MODE_3 (QCOM_GENI_SPI_CPOL | QCOM_GENI_SPI_CPHA)

/* Error codes, the same numbers Linux returns for the same conditions. */
#define GENI_ERR_PARAM (-22)
#define GENI_ERR_PROTO (-71)
#define GENI_ERR_NODEV (-19)
#define GENI_ERR_TIMEOUT (-110)
#define GENI_ERR_IO (-5)
#define GENI_ERR_NOTSUP (-95)

struct QcomGeniSpiInfo {
    UINT32 fwRevision, protocol, ifDisable, hwParam0, geniStatus;
    UINT32 qupHwVersion;
    UINTN txFifoDepth, fifoWidthBits;
    INT32 fifoDisabled;
};

typedef struct QcomGeniSpiDma {
    VOID *ctx;
    VOID (*clean)(VOID *ctx, VOID *virt, UINTN len);        /* write back CPU-dirty lines the engine reads */
    VOID (*cleanInval)(VOID *ctx, VOID *virt, UINTN len);   /* write back and drop before the engine writes */
    VOID (*inval)(VOID *ctx, VOID *virt, UINTN len);        /* drop stale lines after the engine wrote */
    UINT8 *txVirt, *rxVirt;
    UINT64 txPhys, rxPhys;
    UINTN size;
} QcomGeniSpiDma;

typedef struct QcomGeniSpi {
    QcomGeniIo se;                      /* serial engine registers */
    QcomGeniIo wrapper;                 /* QUP wrapper registers (hardware version only) */
    struct QcomGeniSpiInfo info;
    UINTN oversampling, txWm;
    UINTN curBpw;
    UINTN curSpeedHz;
    UINT32 lastMode;
    INT32 lastCs;
    UINTN pollLimit;                    /* iterations of the completion poll before cancel/abort */
    INT32 pollOnly;                     /* 1: switch the engine interrupt outputs off after init */
    UINT32 snapIrq, snapStatus, snapTxfs, snapRxfs;  /* read just before a timed-out transfer is cancelled */
    UINT32 snapDmaTx, snapDmaRx, snapDmaTxin, snapDmaRxin;
    INT32 snapValid;
    UINT32 lastTxIn, lastRxIn;          /* SE_DMA_{TX,RX}_LEN_IN after the latest DMA transfer */
    /* SE DMA mode (for engines whose FIFO interface is disabled and cannot be re-enabled from the
     * host): transfers go through two caller-provided buffers the engine's DMA master can reach at
     * txPhys/rxPhys. The caller owns the translation (SMMU) and the cache policy; the callbacks
     * maintain the CPU caches around each transfer. */
    INT32 useDma;
    QcomGeniSpiDma dma;
    INT32 allowFifoDisabled;            /* try FIFO mode even when IF_DISABLE is set */
    /* The poll delay: the engine driver's IODelay in the kernel, absent (NULL) on the host. A
     * separate pair rather than a QcomGeniIo member, so the shared I/O pair stays two functions. */
    VOID (*delayUs)(VOID *ctx, UINTN us);
    VOID *delayCtx;
} QcomGeniSpi;

/* Read-only: protocol, FIFO geometry, FIFO-disable flag, version. Safe to run before any register
 * write; only valid when the SE clocks are already running (the caller must know that). */
INT32 qcom_geni_spi_read_info(QcomGeniSpi *s);
/* Select FIFO mode and program the controller defaults. Refuses engines not configured for SPI or
 * whose FIFO interface is disabled (those need the GPI DMA path, which this driver does not
 * implement). */
INT32 qcom_geni_spi_init(QcomGeniSpi *s);
INT32 qcom_geni_spi_setup(QcomGeniSpi *s, UINTN mode, UINTN chipSelect);
/* Program the serial clock: divider from the SE source clock (sclkHz) and the requested rate;
 * clkSel is the source index. */
INT32 qcom_geni_spi_set_clock(QcomGeniSpi *s, UINTN speedHz, UINTN sclkHz, UINTN clkSel);
/* One full-duplex (rx and tx), TX-only or RX-only transfer of len bytes (8 bits per word),
 * polled. With useDma set the transfer runs through the SE DMA engine instead of the FIFO. */
INT32 qcom_geni_spi_transfer(QcomGeniSpi *s, const UINT8 *tx, UINT8 *rx, UINTN len, INT32 keepCs);

#ifdef __cplusplus
}
#endif
#endif /* QCOM_GENI_SPI_H */

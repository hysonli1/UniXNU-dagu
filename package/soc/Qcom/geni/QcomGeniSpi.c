/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The GENI SPI master of QcomGeniSpi.h: see the header for the register sources.
 *
 * Touch/GeniSpi.c's control flow, register sequences and return codes are kept as they are; the
 * shared pieces now come from QcomGeniSe.c -- qcom_geni_se_io_init for geni_se_init's defaults,
 * qcom_geni_se_select_fifo for the FIFO-mode selection, qcom_geni_se_config_packing for
 * se_get_packing_config, qcom_geni_se_irq_clear for the latch sweep and the cancel/abort
 * doorbells for recover(). Three deliberate differences, none of them visible to a caller:
 *   - the FIFO-mode selection also enables SE_GENI_S_IRQ_EN bit 0 (S_CMD_DONE). The legacy file
 *     left it clear; the slave side issues no command here, so the bit can never fire. It is the
 *     value Linux's geni_se_select_fifo_mode programs, which is what the shared helper is.
 *   - a HW_PARAM depth field that reads zero takes the smallest depth these engines have (16)
 *     instead of failing the geometry check. An engine with the register absent reports no FIFO
 *     width either, which the check still catches, so nothing is waved through.
 *   - the poll delay is a callback pair on the engine (delayUs/delayCtx), not a member of the I/O
 *     pair, so a caller can pass the same QcomGeniIo to the SE core and keep IODelay to itself.
 * Types: package/core/Common/types.h (UINT8/UINT32/UINT64/INT32/UINTN/VOID). */
#include "QcomGeniSpi.h"

static UINT32 rd(QcomGeniSpi *s, UINT32 reg) { return s->se.rd(s->se.ctx, reg); }
static VOID wr(QcomGeniSpi *s, UINT32 reg, UINT32 v) { s->se.wr(s->se.ctx, reg, v); }
static VOID rmw_set(QcomGeniSpi *s, UINT32 reg, UINT32 bits) { wr(s, reg, rd(s, reg) | bits); }
static VOID delay(QcomGeniSpi *s, UINTN us) { if (s->delayUs) s->delayUs(s->delayCtx, us); }

/* The engine-wide latches plus the two DMA channels, then every interrupt line on: the same
 * sweep geni_spi_init() has always made before programming anything. */
static VOID irq_clear(QcomGeniSpi *s)
{
    qcom_geni_se_irq_clear(&s->se);
    wr(s, SE_DMA_TX_IRQ_CLR, 0xffffffffu);
    wr(s, SE_DMA_RX_IRQ_CLR, 0xffffffffu);
    wr(s, SE_IRQ_EN, 0xffffffffu);
}

/* FIFO words hold fifoWidthBits/8 packed bytes at 8 bits per word. */
static UINTN bytes_per_word(const QcomGeniSpi *s) { return s->info.fifoWidthBits / 8u; }

INT32 qcom_geni_spi_read_info(QcomGeniSpi *s)
{
    if (!s || !s->se.rd || !s->wrapper.rd) return GENI_ERR_PARAM;
    const UINT32 fw = rd(s, SE_GENI_FW_REVISION);
    s->info.fwRevision = fw;
    s->info.protocol = qcomGeniSeProtoFromRevision(fw);
    s->info.ifDisable = rd(s, SE_GENI_IF_DISABLE);
    s->info.fifoDisabled = (s->info.ifDisable & 1u) != 0u;
    s->info.geniStatus = rd(s, SE_GENI_STATUS);
    s->info.hwParam0 = rd(s, SE_GENI_HW_PARAM_0);
    s->info.qupHwVersion = s->wrapper.rd(s->wrapper.ctx, QUPV3_HW_VER_REG);
    const UINT32 major = s->info.qupHwVersion >> 28, minor = (s->info.qupHwVersion >> 16) & 0xfffu;
    /* QUP v3.10 and later widened the FIFO depth field from 6 to 8 bits. */
    const UINT32 mask = ((major == 3u && minor >= 10u) || major > 3u)
                            ? ((UINT32)QCOM_GENI_FIFO_DEPTH_WIDE_MASK << QCOM_GENI_FIFO_DEPTH_SHIFT)
                            : ((UINT32)QCOM_GENI_FIFO_DEPTH_MASK << QCOM_GENI_FIFO_DEPTH_SHIFT);
    s->info.txFifoDepth = qcom_geni_se_fifo_depth(s->info.hwParam0, mask);
    s->info.fifoWidthBits = qcom_geni_se_get_tx_fifo_width(&s->se);
    return 0;
}

/* 8-bit words, four per FIFO word, MSB first inside each byte: the values the vendor sequence
 * programs (and the 0x7f8fe / 0xffefe pair the I2C core installs). */
static VOID set_word_len(QcomGeniSpi *s, UINTN bpw, INT32 msbFirst)
{
    const UINTN pack = (s->info.fifoWidthBits % bpw) ? 1u : s->info.fifoWidthBits / bpw;
    qcom_geni_se_config_packing(&s->se, (UINT32)bpw, (UINT32)pack, msbFirst ? (BOOL)1 : (BOOL)0);
    wr(s, SE_SPI_WORD_LEN, (UINT32)((bpw - QCOM_GENI_SPI_WORD_LEN_MIN) & 0x3ffu));
}

INT32 qcom_geni_spi_init(QcomGeniSpi *s)
{
    INT32 r = qcom_geni_spi_read_info(s);
    if (r) return r;
    if (s->info.protocol != QCOM_GENI_PROTO_SPI) return GENI_ERR_PROTO;
    if (s->useDma && (!s->dma.txVirt || !s->dma.rxVirt || !s->dma.txPhys || !s->dma.rxPhys ||
                      !s->dma.size))
        return GENI_ERR_PARAM;
    /* GPI DMA path not implemented: an engine whose FIFO is off can only be driven through SE
     * DMA (or with allowFifoDisabled, by pretending the FIFO is there). */
    if (s->info.fifoDisabled && !s->allowFifoDisabled && !s->useDma) return GENI_ERR_NOTSUP;
    if (s->info.txFifoDepth < 4u || s->info.fifoWidthBits != 32u) return GENI_ERR_NODEV;

    /* geni_se_init: the QUP defaults plus the four interrupt lines this core drives. */
    irq_clear(s);
    qcom_geni_se_io_init(&s->se, QCOM_GENI_IRQ_M_EN | QCOM_GENI_IRQ_S_EN | QCOM_GENI_IRQ_DMA_TX_EN |
                                     QCOM_GENI_IRQ_DMA_RX_EN);
    wr(s, SE_GENI_DMA_MODE_EN, rd(s, SE_GENI_DMA_MODE_EN) & ~QCOM_GENI_DMA_MODE_EN);
    wr(s, SE_GENI_RX_WATERMARK_REG, (UINT32)(s->info.txFifoDepth - 3u));
    wr(s, SE_GENI_RX_RFR_WATERMARK_REG, (UINT32)(s->info.txFifoDepth - 2u));
    rmw_set(s, SE_GENI_M_IRQ_EN, QCOM_GENI_M_COMMON_IRQ_EN);
    rmw_set(s, SE_GENI_S_IRQ_EN, QCOM_GENI_S_COMMON_IRQ_EN);
    s->txWm = 1;
    const UINT32 major = s->info.qupHwVersion >> 28, minor = (s->info.qupHwVersion >> 16) & 0xfffu;
    s->oversampling = (major == 1u && minor == 0u) ? 2u : 1u;

    /* FIFO mode selection: the four sources a polled transfer runs on, DMA mode off. */
    irq_clear(s);
    qcom_geni_se_select_fifo(&s->se, QCOM_GENI_PROTO_SPI);
    wr(s, SE_SPI_LOOPBACK, 0);
    wr(s, SE_SPI_DEMUX_SEL, 0);
    wr(s, SE_SPI_CPHA, 0);
    wr(s, SE_SPI_CPOL, 0);
    wr(s, SE_SPI_DEMUX_OUTPUT_INV, 0);
    /* Chip select is never driven manually. */
    wr(s, SE_SPI_TRANS_CFG, rd(s, SE_SPI_TRANS_CFG) & ~QCOM_GENI_SPI_CS_TOGGLE);
    s->curBpw = 0;
    s->curSpeedHz = 0;
    s->lastMode = 0;
    s->lastCs = 0;
    if (!s->pollLimit) s->pollLimit = 1000000;
    if (s->useDma) {
        /* geni_se_select_dma_mode: drop the FIFO interrupt sources and hand the engine to its
         * DMA master. */
        irq_clear(s);
        wr(s, SE_GENI_M_IRQ_EN,
           rd(s, SE_GENI_M_IRQ_EN) &
               ~(QCOM_GENI_M_CMD_DONE_EN | QCOM_GENI_M_TX_FIFO_WATERMARK_EN |
                 QCOM_GENI_M_RX_FIFO_WATERMARK_EN | QCOM_GENI_M_RX_FIFO_LAST_EN));
        wr(s, SE_GENI_DMA_MODE_EN, rd(s, SE_GENI_DMA_MODE_EN) | QCOM_GENI_DMA_MODE_EN);
    }
    /* Status registers stay pollable; no unhandled interrupt reaches the GIC. */
    if (s->pollOnly == 1) wr(s, SE_IRQ_EN, 0);
    return 0;
}

INT32 qcom_geni_spi_setup(QcomGeniSpi *s, UINTN mode, UINTN chipSelect)
{
    if (chipSelect > 15u) return GENI_ERR_PARAM;
    const UINTN changed = (UINTN)s->lastMode ^ mode;
    const INT32 csChanged = (s->lastCs != (INT32)chipSelect) ? 1 : 0;
    s->lastCs = (INT32)chipSelect;
    s->lastMode = (UINT32)mode;
    if (changed & QCOM_GENI_SPI_LSB_FIRST) s->curBpw = 0;
    if (changed & QCOM_GENI_SPI_LOOP)
        wr(s, SE_SPI_LOOPBACK, (mode & QCOM_GENI_SPI_LOOP) ? QCOM_GENI_SPI_LOOPBACK_ENABLE : 0u);
    if (csChanged) wr(s, SE_SPI_DEMUX_SEL, (UINT32)chipSelect);
    if (changed & QCOM_GENI_SPI_CPHA)
        wr(s, SE_SPI_CPHA, (mode & QCOM_GENI_SPI_CPHA) ? QCOM_GENI_SPI_CPHA_BIT : 0u);
    if (changed & QCOM_GENI_SPI_CPOL)
        wr(s, SE_SPI_CPOL, (mode & QCOM_GENI_SPI_CPOL) ? QCOM_GENI_SPI_CPOL_BIT : 0u);
    if ((changed & QCOM_GENI_SPI_CS_HIGH) || (csChanged && (mode & QCOM_GENI_SPI_CS_HIGH)))
        wr(s, SE_SPI_DEMUX_OUTPUT_INV,
           (mode & QCOM_GENI_SPI_CS_HIGH) ? (1u << chipSelect) : 0u);
    return 0;
}

INT32 qcom_geni_spi_set_clock(QcomGeniSpi *s, UINTN speedHz, UINTN sclkHz, UINTN clkSel)
{
    if (!speedHz || !sclkHz || clkSel > 7u || !s->oversampling) return GENI_ERR_PARAM;
    const UINT64 denom = (UINT64)s->oversampling * (UINT64)speedHz;
    const UINT64 div = ((UINT64)sclkHz + denom - 1u) / denom;
    if (div == 0u || div > QCOM_GENI_CLK_DIV_MAX) return GENI_ERR_PARAM;
    wr(s, SE_GENI_CLK_SEL, (UINT32)clkSel);
    wr(s, SE_GENI_SER_M_CLK_CFG, ((UINT32)div << QCOM_GENI_CLK_DIV_SHIFT) | QCOM_GENI_SER_CLK_EN);
    s->curSpeedHz = speedHz;
    return 0;
}

struct xfer {
    const UINT8 *tx;
    UINT8 *rx;
    UINTN txRem, rxRem, len;
};

static INT32 handle_tx(QcomGeniSpi *s, struct xfer *x)
{
    const UINTN bpw = bytes_per_word(s);
    UINTN max = (UINTN)(s->info.txFifoDepth - s->txWm) * bpw;
    if (x->txRem < max) max = x->txRem;
    const UINT8 *p = x->tx + (x->len - x->txRem);
    UINTN i = 0;
    while (i < max) {
        UINT32 word = 0;
        const UINTN n = (max - i < bpw) ? max - i : bpw;
        for (UINTN j = 0; j < n; j++) word |= (UINT32)p[i++] << (8 * j);
        wr(s, SE_GENI_TX_FIFOn, word);
    }
    x->txRem -= max;
    if (!x->txRem) {
        wr(s, SE_GENI_TX_WATERMARK_REG, 0);
        return 0;
    }
    return 1;
}

static VOID handle_rx(QcomGeniSpi *s, struct xfer *x)
{
    const UINTN bpw = bytes_per_word(s);
    const UINT32 st = rd(s, SE_GENI_RX_FIFO_STATUS);
    UINTN bytes = (UINTN)(st & QCOM_GENI_RX_FIFO_WC_MASK) * bpw;
    if (st & QCOM_GENI_RX_FIFO_LAST) {
        const UINTN valid = (st >> QCOM_GENI_RX_FIFO_LAST_VALID_SHIFT) & QCOM_GENI_RX_FIFO_LAST_VALID_MASK;
        if (valid && valid < 4u) bytes -= bpw - valid;
    }
    if (!x->rx) {
        for (UINTN i = 0; i < (bytes + bpw - 1) / bpw; i++) (void)rd(s, SE_GENI_RX_FIFOn);
        return;
    }
    if (x->rxRem < bytes) bytes = x->rxRem;
    UINT8 *p = x->rx + (x->len - x->rxRem);
    UINTN i = 0;
    while (i < bytes) {
        const UINT32 word = rd(s, SE_GENI_RX_FIFOn);
        const UINTN n = (bytes - i < bpw) ? bytes - i : bpw;
        for (UINTN j = 0; j < n; j++) p[i++] = (UINT8)(word >> (8 * j));
    }
    x->rxRem -= bytes;
}

static INT32 wait_bit(QcomGeniSpi *s, UINT32 bit)
{
    for (UINTN n = 0; n < s->pollLimit; n++) {
        const UINT32 st = rd(s, SE_GENI_M_IRQ_STATUS);
        if (st & bit) {
            wr(s, SE_GENI_M_IRQ_CLEAR, st);
            return 0;
        }
        delay(s, 1);
    }
    return GENI_ERR_TIMEOUT;
}

/* Cancel, then abort: a command that stops acknowledging the cancel is aborted, and one that
 * ignores the abort is left to the caller's error path. */
static VOID recover(QcomGeniSpi *s)
{
    wr(s, SE_GENI_TX_WATERMARK_REG, 0);
    qcom_geni_se_cancel_m_cmd(&s->se);
    if (wait_bit(s, QCOM_GENI_M_CMD_CANCEL_EN | QCOM_GENI_M_CMD_DONE_EN) == 0) return;
    qcom_geni_se_abort_m_cmd(&s->se);
    (void)wait_bit(s, QCOM_GENI_M_CMD_ABORT_EN | QCOM_GENI_M_CMD_DONE_EN);
}

static INT32 transfer_dma(QcomGeniSpi *s, const UINT8 *tx, UINT8 *rx, UINTN len, INT32 keepCs)
{
    QcomGeniSpiDma *d = &s->dma;
    if (len > d->size) return GENI_ERR_PARAM;
    UINT32 cmd = 0;
    if (tx) {
        /* volatile: the buffer may be an uncached device-type mapping, so no merged stores. */
        volatile UINT8 *tv = d->txVirt;
        for (UINTN i = 0; i < len; i++) tv[i] = tx[i];
        if (d->clean) d->clean(d->ctx, d->txVirt, len);
        cmd |= QCOM_GENI_M_CMD_TX_ONLY;
        wr(s, SE_GENI_TX_TRANS_LEN, (UINT32)len);
    }
    if (rx) {
        volatile UINT8 *rv0 = d->rxVirt;
        /* Canary: bytes the engine never wrote stay recognisable. */
        for (UINTN i = 0; i < len; i++) rv0[i] = 0x5a;
        if (d->cleanInval) d->cleanInval(d->ctx, d->rxVirt, len);
        cmd |= QCOM_GENI_M_CMD_RX_ONLY;
        wr(s, SE_GENI_RX_TRANS_LEN, (UINT32)len);
    }
    if (cmd == (QCOM_GENI_M_CMD_TX_ONLY | QCOM_GENI_M_CMD_RX_ONLY)) cmd = QCOM_GENI_M_CMD_TX_RX;
    wr(s, SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr(s, SE_DMA_TX_IRQ_CLR, 0xffffffffu);
    wr(s, SE_DMA_RX_IRQ_CLR, 0xffffffffu);
    wr(s, SE_GENI_M_CMD0, (cmd << QCOM_GENI_M_OPCODE_SHIFT) |
                              (keepCs ? QCOM_GENI_M_PARAM_FRAGMENTATION : 0u));
    /* geni_se_rx_init_dma / geni_se_tx_init_dma: the LEN write starts each direction. */
    if (rx) {
        wr(s, SE_DMA_RX_IRQ_EN_SET, QCOM_GENI_DMA_DONE | QCOM_GENI_DMA_EOT | QCOM_GENI_DMA_AHB_ERR);
        wr(s, SE_DMA_RX_PTR_L, (UINT32)d->rxPhys);
        wr(s, SE_DMA_RX_PTR_H, (UINT32)(d->rxPhys >> 32));
        wr(s, SE_DMA_RX_ATTR, 0);
        wr(s, SE_DMA_RX_LEN, (UINT32)len);
    }
    if (tx) {
        wr(s, SE_DMA_TX_IRQ_EN_SET, QCOM_GENI_DMA_DONE | QCOM_GENI_DMA_EOT | QCOM_GENI_DMA_AHB_ERR);
        wr(s, SE_DMA_TX_PTR_L, (UINT32)d->txPhys);
        wr(s, SE_DMA_TX_PTR_H, (UINT32)(d->txPhys >> 32));
        wr(s, SE_DMA_TX_ATTR, QCOM_GENI_DMA_TX_ATTR_EOT_BUF);
        wr(s, SE_DMA_TX_LEN, (UINT32)len);
    }
    INT32 txDone = !tx, rxDone = !rx, status = GENI_ERR_TIMEOUT;
    for (UINTN n = 0; n < s->pollLimit; n++) {
        const UINT32 ts = tx ? rd(s, SE_DMA_TX_IRQ_STAT) : 0;
        const UINT32 rs = rx ? rd(s, SE_DMA_RX_IRQ_STAT) : 0;
        const UINT32 ms = rd(s, SE_GENI_M_IRQ_STATUS);
        if (ts) wr(s, SE_DMA_TX_IRQ_CLR, ts);
        if (rs) wr(s, SE_DMA_RX_IRQ_CLR, rs);
        if (ms) wr(s, SE_GENI_M_IRQ_CLEAR, ms);
        if ((ts & QCOM_GENI_DMA_AHB_ERR) || (rs & QCOM_GENI_DMA_AHB_ERR) ||
            (ms & QCOM_GENI_SPI_M_ERRORS)) {
            status = GENI_ERR_IO;
            break;
        }
        if (ts & QCOM_GENI_DMA_DONE) txDone = 1;
        if (rs & QCOM_GENI_DMA_DONE) rxDone = 1;
        if (txDone && rxDone) { status = 0; break; }
        delay(s, 1);
    }
    s->lastTxIn = tx ? rd(s, SE_DMA_TX_LEN_IN) : 0;
    s->lastRxIn = rx ? rd(s, SE_DMA_RX_LEN_IN) : 0;
    if (status == 0) {
        if (rx) {
            if (d->inval) d->inval(d->ctx, d->rxVirt, len);
            volatile UINT8 *rv = d->rxVirt;
            for (UINTN i = 0; i < len; i++) rx[i] = rv[i];
        }
        return 0;
    }
    s->snapDmaTx = rd(s, SE_DMA_TX_IRQ_STAT);
    s->snapDmaRx = rd(s, SE_DMA_RX_IRQ_STAT);
    s->snapDmaTxin = rd(s, SE_DMA_TX_LEN_IN);
    s->snapDmaRxin = rd(s, SE_DMA_RX_LEN_IN);
    s->snapIrq = rd(s, SE_GENI_M_IRQ_STATUS);
    s->snapStatus = rd(s, SE_GENI_STATUS);
    s->snapTxfs = rd(s, SE_GENI_TX_FIFO_STATUS);
    s->snapRxfs = rd(s, SE_GENI_RX_FIFO_STATUS);
    s->snapValid = 1;
    recover(s);
    wr(s, SE_DMA_TX_FSM_RST, 1);
    wr(s, SE_DMA_RX_FSM_RST, 1);
    return status;
}

INT32 qcom_geni_spi_transfer(QcomGeniSpi *s, const UINT8 *tx, UINT8 *rx, UINTN len, INT32 keepCs)
{
    if (!s || !len || len > QCOM_GENI_TRANS_LEN_MASK || (!tx && !rx) || !s->curSpeedHz)
        return GENI_ERR_PARAM;
    if (s->curBpw != 8u) {
        set_word_len(s, 8u, (s->lastMode & QCOM_GENI_SPI_LSB_FIRST) ? 0 : 1);
        s->curBpw = 8u;
    }
    if (s->useDma) return transfer_dma(s, tx, rx, len, keepCs);

    struct xfer x = {tx, rx, tx ? len : 0u, rx ? len : 0u, len};
    UINT32 cmd = 0;
    if (tx) {
        cmd |= QCOM_GENI_M_CMD_TX_ONLY;
        wr(s, SE_GENI_TX_TRANS_LEN, (UINT32)len);
    }
    if (rx) {
        cmd |= QCOM_GENI_M_CMD_RX_ONLY;
        wr(s, SE_GENI_RX_TRANS_LEN, (UINT32)len);
    }
    if (cmd == (QCOM_GENI_M_CMD_TX_ONLY | QCOM_GENI_M_CMD_RX_ONLY)) cmd = QCOM_GENI_M_CMD_TX_RX;
    wr(s, SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
    wr(s, SE_GENI_M_CMD0, (cmd << QCOM_GENI_M_OPCODE_SHIFT) |
                              (keepCs ? QCOM_GENI_M_PARAM_FRAGMENTATION : 0u));
    if (tx && handle_tx(s, &x)) wr(s, SE_GENI_TX_WATERMARK_REG, (UINT32)s->txWm);
    INT32 status = GENI_ERR_TIMEOUT;
    for (UINTN n = 0; n < s->pollLimit; n++) {
        const UINT32 st = rd(s, SE_GENI_M_IRQ_STATUS);
        if (!st) {
            delay(s, 1);
            continue;
        }
        wr(s, SE_GENI_M_IRQ_CLEAR, st);
        if (st & QCOM_GENI_SPI_M_ERRORS) {
            status = GENI_ERR_IO;
            break;
        }
        if (st & (QCOM_GENI_M_RX_FIFO_WATERMARK_EN | QCOM_GENI_M_RX_FIFO_LAST_EN)) handle_rx(s, &x);
        if ((st & QCOM_GENI_M_TX_FIFO_WATERMARK_EN) && tx) handle_tx(s, &x);
        if (st & QCOM_GENI_M_CMD_DONE_EN) {
            if (rx && x.rxRem) handle_rx(s, &x);
            status = (x.txRem || x.rxRem) ? GENI_ERR_IO : 0;
            if (x.txRem) wr(s, SE_GENI_TX_WATERMARK_REG, 0);
            return status;
        }
    }
    s->snapDmaTx = rd(s, SE_DMA_TX_IRQ_STAT);
    s->snapDmaRx = rd(s, SE_DMA_RX_IRQ_STAT);
    s->snapDmaTxin = rd(s, SE_DMA_TX_LEN_IN);
    s->snapDmaRxin = rd(s, SE_DMA_RX_LEN_IN);
    s->snapIrq = rd(s, SE_GENI_M_IRQ_STATUS);
    s->snapStatus = rd(s, SE_GENI_STATUS);
    s->snapTxfs = rd(s, SE_GENI_TX_FIFO_STATUS);
    s->snapRxfs = rd(s, SE_GENI_RX_FIFO_STATUS);
    s->snapValid = 1;
    recover(s);
    return status;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The GENI I2C state machine of QcomGeniI2c.h.
 *
 * Control flow, phase names, status-bit decisions and counters are those of Backlight/GeniI2c.c;
 * only the register window (QcomGeniSe.h), the bring-up block (qcom_geni_se_io_init), the
 * packing vectors (qcom_geni_se_config_packing) and the cancel/abort doorbells
 * (qcom_geni_se_cancel_m_cmd / _abort_m_cmd) now come from the shared core. */
#include "QcomGeniI2c.h"

static UINT32 rd(QcomGeniI2c *g, UINT32 reg) { return g->io.rd(g->io.ctx, reg); }
static VOID wr(QcomGeniI2c *g, UINT32 reg, UINT32 value) { g->io.wr(g->io.ctx, reg, value); }

INT32 qcom_geni_i2c_prepare(QcomGeniI2c *g, const QcomGeniIo *io, UINT8 address, UINT32 *config)
{
    for (UINTN i = 0; i < sizeof *g; ++i) ((UINT8 *)g)[i] = 0;
    g->io = *io;
    g->address = address;

    const UINT32 proto = qcom_geni_se_get_proto(io), clock = rd(g, SE_GENI_SER_M_CLK_CFG);
    if (config) *config = (proto << 24) | (clock & 0xffffffu);
    if (proto != QCOM_GENI_PROTO_I2C || (rd(g, SE_GENI_IF_DISABLE) & 1u) || !(clock & 1u) ||
        !rd(g, SE_I2C_SCL_COUNTERS))
        return -1;

    /* QUP defaults (CGC/OUTPUT/FORCE/GSI plus the master interrupt line), then FIFO mode: the
     * DMA master stays off, 8-bit words pack four to a FIFO word, least significant byte first
     * on the wire (the 0x7f8fe / 0xffefe pair the three call sites used to write by hand). */
    qcom_geni_se_io_init(io, QCOM_GENI_IRQ_M_EN);
    wr(g, SE_GENI_DMA_MODE_EN, 0u);
    qcom_geni_se_config_packing(io, 8u, 4u, (BOOL)1);
    wr(g, SE_GENI_TX_WATERMARK_REG, 0u);
    g->txFifoWords = qcom_geni_se_get_tx_fifo_depth(io);
    g->rxFifoWords = qcom_geni_se_get_rx_fifo_depth(io);
    wr(g, SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
    /* Exactly the bits this core handles: one the boot loader left enabled (RX watermark, RX
     * last) would hold the level line up. */
    wr(g, SE_GENI_M_IRQ_EN, QCOM_GENI_I2C_M_IRQ_WANTED);
    return 0;
}

static UINT32 cmd0(QcomGeniI2c *g, UINT32 opcode, INT32 hold)
{
    return (opcode << QCOM_GENI_M_OPCODE_SHIFT) |
           ((UINT32)g->address << QCOM_GENI_I2C_ADDRESS_SHIFT) |
           (hold ? QCOM_GENI_I2C_STOP_STRETCH : 0u);
}

/* Starts one write command of length bytes (at most 8); the data goes in when the engine asks
 * for it (TX watermark). */
static VOID write_command(QcomGeniI2c *g, const UINT8 *bytes, UINT32 length, INT32 hold)
{
    g->tx[0] = g->tx[1] = 0;
    for (UINT32 i = 0; i < length; ++i) g->tx[i / 4] |= (UINT32)bytes[i] << (8 * (i % 4));
    g->txWords = (UINT8)((length + 3) / 4);
    g->length = length;
    g->hold = (UINT8)hold;
    wr(g, SE_GENI_TX_TRANS_LEN, length);
    wr(g, SE_GENI_M_CMD0, cmd0(g, QCOM_GENI_I2C_OP_WRITE, hold));
    wr(g, SE_GENI_TX_WATERMARK_REG, 1u);
    g->phase = QcomGeniI2cTxWait;
}

INT32 qcom_geni_i2c_start_write(QcomGeniI2c *g, UINT8 reg, UINT8 value)
{
    if (g->phase != QcomGeniI2cIdle) return -1;
    g->reading = 0; g->reg = reg; g->value = value; g->error = QcomGeniI2cOk;
    const UINT8 bytes[2] = {reg, value};
    write_command(g, bytes, 2, 0);
    return 0;
}

INT32 qcom_geni_i2c_start_read(QcomGeniI2c *g, UINT8 reg)
{
    if (g->phase != QcomGeniI2cIdle) return -1;
    g->reading = 1; g->rxLength = 1; g->reg = reg; g->error = QcomGeniI2cOk;
    write_command(g, &reg, 1, 1);
    return 0;
}

INT32 qcom_geni_i2c_start_write_bytes(QcomGeniI2c *g, const UINT8 *bytes, UINT32 length)
{
    if (g->phase != QcomGeniI2cIdle || !length || length > QCOM_GENI_I2C_MAX_CMD_BYTES) return -1;
    g->reading = 0; g->error = QcomGeniI2cOk;
    write_command(g, bytes, length, 0);
    return 0;
}

INT32 qcom_geni_i2c_start_read_bytes(QcomGeniI2c *g, const UINT8 *bytes, UINT32 length,
                                     UINT32 readLength)
{
    if (g->phase != QcomGeniI2cIdle || !length || length > QCOM_GENI_I2C_MAX_READ_BYTES ||
        !readLength || readLength > QCOM_GENI_I2C_MAX_READ_BYTES)
        return -1;
    g->reading = 1; g->rxLength = (UINT8)readLength; g->error = QcomGeniI2cOk;
    write_command(g, bytes, length, 1);
    return 0;
}

INT32 qcom_geni_i2c_start_write_buffer(QcomGeniI2c *g, const UINT8 *bytes, UINT32 length)
{
    if (g->phase != QcomGeniI2cIdle || !bytes || !length) return -1;
    g->reading = 0; g->error = QcomGeniI2cOk;
    g->txBuffer = bytes; g->txDone = 0;
    g->txWords = 0;
    g->length = length;
    g->hold = 0;
    wr(g, SE_GENI_TX_TRANS_LEN, length);
    wr(g, SE_GENI_M_CMD0, cmd0(g, QCOM_GENI_I2C_OP_WRITE, 0));
    wr(g, SE_GENI_TX_WATERMARK_REG, 1u);
    g->phase = QcomGeniI2cTxWait;
    return 0;
}

INT32 qcom_geni_i2c_start_read_buffer(QcomGeniI2c *g, const UINT8 *command, UINT32 commandLength,
                                      UINT8 *buffer, UINT32 length)
{
    if (g->phase != QcomGeniI2cIdle || !command || !commandLength ||
        commandLength > QCOM_GENI_I2C_MAX_CMD_BYTES || !buffer || !length)
        return -1;
    g->reading = 1; g->error = QcomGeniI2cOk;
    g->rxBuffer = buffer; g->rxDone = 0; g->rxTotal = length;
    write_command(g, command, commandLength, 1);
    return 0;
}

/* Fills the free TX FIFO words (a watermark event that finds the FIFO full writes nothing); the
 * last word in ends the TX wait. */
static VOID feed(QcomGeniI2c *g)
{
    const UINT32 used = rd(g, SE_GENI_TX_FIFO_STATUS) & QCOM_GENI_TX_FIFO_WC_MASK;
    UINT32 room = used < g->txFifoWords ? g->txFifoWords - used : 0;
    while (room && g->txDone < g->length) {
        UINT32 word = 0;
        for (UINTN k = 0; k < 4 && g->txDone < g->length; ++k)
            word |= (UINT32)g->txBuffer[g->txDone++] << (8 * k);
        wr(g, SE_GENI_TX_FIFOn, word);
        --room;
    }
    if (g->txDone == g->length) {
        wr(g, SE_GENI_TX_WATERMARK_REG, 0u);
        g->phase = QcomGeniI2cWriteDone;
    }
}

/* Empties the RX FIFO into the read buffer; words past the requested length are dropped. */
static VOID drain(QcomGeniI2c *g)
{
    for (UINT32 words = rd(g, SE_GENI_RX_FIFO_STATUS) & QCOM_GENI_RX_FIFO_WC_MASK; words; --words) {
        const UINT32 word = rd(g, SE_GENI_RX_FIFOn);
        for (UINTN k = 0; k < 4 && g->rxBuffer && g->rxDone < g->rxTotal; ++k)
            g->rxBuffer[g->rxDone++] = (UINT8)(word >> (8 * k));
    }
}

static INT32 finish(QcomGeniI2c *g, INT32 error, UINT32 status)
{
    g->phase = QcomGeniI2cIdle;
    wr(g, SE_GENI_TX_WATERMARK_REG, 0u);
    if (g->rxBuffer) {
        /* A failed or cancelled read can leave words behind; the next transfer must not take
         * them. */
        if (error) {
            UINT8 *keep = g->rxBuffer;
            g->rxBuffer = 0;
            drain(g);
            g->rxBuffer = keep;
        }
        wr(g, SE_GENI_M_IRQ_EN, QCOM_GENI_I2C_M_IRQ_WANTED);
    }
    g->txBuffer = 0; g->rxBuffer = 0;
    if (!error) { g->done++; return QcomGeniI2cDone; }
    g->error = (UINT8)error;
    g->errorStatus = status;
    g->failed++;
    return QcomGeniI2cFailed;
}

INT32 qcom_geni_i2c_event(QcomGeniI2c *g, UINT32 status)
{
    if (!status) return QcomGeniI2cPending;
    switch (g->phase) {
    case QcomGeniI2cIdle:
        g->stray++;
        return QcomGeniI2cPending;
    case QcomGeniI2cCancelling:
        if (status & QCOM_GENI_M_CMD_CANCEL_EN) return finish(g, QcomGeniI2cErrTimeout, g->errorStatus);
        return QcomGeniI2cPending;
    case QcomGeniI2cAborting:
        if (status & QCOM_GENI_M_CMD_ABORT_EN) return finish(g, QcomGeniI2cErrTimeout, g->errorStatus);
        return QcomGeniI2cPending;
    default:
        break;
    }
    /* A failed command also ends with CMD_DONE; the error bits decide. */
    if (status & QCOM_GENI_I2C_M_ERRORS) return finish(g, QcomGeniI2cErrBus, status);
    if (g->phase == QcomGeniI2cTxWait) {
        if ((status & QCOM_GENI_M_TX_FIFO_WATERMARK_EN) && g->txBuffer) feed(g);
        else if (status & QCOM_GENI_M_TX_FIFO_WATERMARK_EN) {
            for (UINTN i = 0; i < g->txWords; ++i) wr(g, SE_GENI_TX_FIFOn, g->tx[i]);
            wr(g, SE_GENI_TX_WATERMARK_REG, 0u);
            g->phase = QcomGeniI2cWriteDone;
        }
        if (!(status & QCOM_GENI_M_CMD_DONE_EN)) return QcomGeniI2cPending;
        /* done before the data went in */
        if (g->phase == QcomGeniI2cTxWait) return finish(g, QcomGeniI2cErrState, status);
    }
    if (g->phase == QcomGeniI2cReadDone && g->rxBuffer) {
        drain(g);
        if (!(status & QCOM_GENI_M_CMD_DONE_EN)) return QcomGeniI2cPending;
        drain(g);   /* the last words can land after the status was read */
        return g->rxDone == g->rxTotal ? finish(g, QcomGeniI2cOk, 0) : finish(g, QcomGeniI2cErrNoData, status);
    }
    if (!(status & QCOM_GENI_M_CMD_DONE_EN)) return QcomGeniI2cPending;
    if (g->phase == QcomGeniI2cWriteDone) {
        if (!g->reading) return finish(g, QcomGeniI2cOk, 0);
        if (g->rxBuffer) {
            const UINT32 mark = g->rxFifoWords > 1 ? g->rxFifoWords - 1 : 1;
            wr(g, SE_GENI_RX_WATERMARK_REG, mark);
            wr(g, SE_GENI_RX_RFR_WATERMARK_REG, g->rxFifoWords);
            wr(g, SE_GENI_M_IRQ_EN, QCOM_GENI_I2C_M_IRQ_WANTED | QCOM_GENI_M_RX_FIFO_WATERMARK_EN |
                                        QCOM_GENI_M_RX_FIFO_LAST_EN);
            wr(g, SE_GENI_RX_TRANS_LEN, g->rxTotal);
        } else wr(g, SE_GENI_RX_TRANS_LEN, g->rxLength);
        wr(g, SE_GENI_M_CMD0, cmd0(g, QCOM_GENI_I2C_OP_READ, 0));
        g->phase = QcomGeniI2cReadDone;
        return QcomGeniI2cPending;
    }
    /* QcomGeniI2cReadDone, single-register form. */
    if (!(rd(g, SE_GENI_RX_FIFO_STATUS) & QCOM_GENI_RX_FIFO_WC_MASK))
        return finish(g, QcomGeniI2cErrNoData, status);
    g->rx = rd(g, SE_GENI_RX_FIFOn);
    g->data = (UINT8)g->rx;
    return finish(g, QcomGeniI2cOk, 0);
}

INT32 qcom_geni_i2c_poll(QcomGeniI2c *g)
{
    const UINT32 status = rd(g, SE_GENI_M_IRQ_STATUS);
    if (status) wr(g, SE_GENI_M_IRQ_CLEAR, status);
    return g->phase == QcomGeniI2cIdle ? QcomGeniI2cPending : qcom_geni_i2c_event(g, status);
}

INT32 qcom_geni_i2c_timeout(QcomGeniI2c *g)
{
    switch (g->phase) {
    case QcomGeniI2cIdle:
        return QcomGeniI2cPending;
    case QcomGeniI2cCancelling:
        qcom_geni_se_abort_m_cmd(&g->io);
        g->phase = QcomGeniI2cAborting;
        return QcomGeniI2cPending;
    case QcomGeniI2cAborting:
        return finish(g, QcomGeniI2cErrTimeout, g->errorStatus);
    default:
        g->timeouts++;
        g->errorStatus = rd(g, SE_GENI_M_IRQ_STATUS);
        wr(g, SE_GENI_TX_WATERMARK_REG, 0u);
        qcom_geni_se_cancel_m_cmd(&g->io);
        g->phase = QcomGeniI2cCancelling;
        return QcomGeniI2cPending;
    }
}

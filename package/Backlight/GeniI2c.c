/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "GeniI2c.h"

static UINT32 rd(GeniI2c *g, UINT32 reg) {return g->io.read(g->io.ctx, reg);}
static void wr(GeniI2c *g, UINT32 reg, UINT32 value) {g->io.write(g->io.ctx, reg, value);}

/* A FIFO depth field (bits 21:16); a field that reads zero takes the smallest depth these engines have. */
static UINT32 fifo_words(UINT32 param)
{
    const UINT32 words = (param >> 16) & 0x3fu;
    return words ? words : 16u;
}

INT32 geni_i2c_prepare(GeniI2c *g, const GeniIo *io, UINT8 address, UINT32 *config)
{
    for (UINTN i = 0; i < sizeof *g; ++i) ((UINT8 *)g)[i] = 0;
    g->io = *io;
    g->address = address;
    const UINT32 proto = (rd(g, GENI_FW_REVISION) >> 8) & 0xffu, clock = rd(g, GENI_CLK_CFG);
    if (config) *config = (proto << 24) | (clock & 0xffffffu);
    if (proto != GENI_PROTO_I2C || (rd(g, GENI_IF_DISABLE) & 1u) || !(clock & 1u) || !rd(g, GENI_SCL_COUNTERS)) return -1;
    wr(g, GENI_DMA_MODE, 0);
    /* 8-bit words, 4 per FIFO word, least significant byte first on the wire. */
    wr(g, GENI_TX_PACK0, 0x7f8fe); wr(g, GENI_TX_PACK1, 0xffefe);
    wr(g, GENI_RX_PACK0, 0x7f8fe); wr(g, GENI_RX_PACK1, 0xffefe);
    wr(g, GENI_BYTE_GRAN, 0);
    wr(g, GENI_TX_WATERMARK, 0);
    g->tx_fifo_words = fifo_words(rd(g, GENI_HW_PARAM_0));
    g->rx_fifo_words = fifo_words(rd(g, GENI_HW_PARAM_1));
    wr(g, GENI_M_IRQ_CLEAR, 0xffffffffu);
    /* Exactly the bits this core handles: one the boot loader left enabled (RX watermark, RX last) would hold the level line up. */
    wr(g, GENI_M_IRQ_EN, GENI_M_IRQ_WANTED);
    wr(g, GENI_SE_IRQ_EN, rd(g, GENI_SE_IRQ_EN) | GENI_SE_M_IRQ_EN);
    return 0;
}

/* Starts one write command of length bytes (at most 8); the data goes in when the engine asks for it (TX watermark). */
static void write_command(GeniI2c *g, const UINT8 *bytes, UINT32 length, INT32 hold)
{
    g->tx[0] = g->tx[1] = 0;
    for (UINT32 i = 0; i < length; ++i) g->tx[i / 4] |= (UINT32)bytes[i] << (8 * (i % 4));
    g->tx_words = (UINT8)((length + 3) / 4);
    g->length = length;
    g->hold = (UINT8)hold;
    wr(g, GENI_TX_LEN, length);
    wr(g, GENI_M_CMD0, (GENI_OP_WRITE << 27) | ((UINT32)g->address << 9) | (hold ? GENI_STOP_STRETCH : 0));
    wr(g, GENI_TX_WATERMARK, 1);
    g->phase = GeniTxWait;
}

INT32 geni_i2c_start_write(GeniI2c *g, UINT8 reg, UINT8 value)
{
    if (g->phase != GeniIdle) return -1;
    g->reading = 0; g->reg = reg; g->value = value; g->error = GeniOk;
    const UINT8 bytes[2] = {reg, value};
    write_command(g, bytes, 2, 0);
    return 0;
}

INT32 geni_i2c_start_read(GeniI2c *g, UINT8 reg)
{
    if (g->phase != GeniIdle) return -1;
    g->reading = 1; g->rx_length = 1; g->reg = reg; g->error = GeniOk;
    write_command(g, &reg, 1, 1);
    return 0;
}

INT32 geni_i2c_start_write_bytes(GeniI2c *g, const UINT8 *bytes, UINT32 length)
{
    if (g->phase != GeniIdle || !length || length > 8) return -1;
    g->reading = 0; g->error = GeniOk;
    write_command(g, bytes, length, 0);
    return 0;
}

INT32 geni_i2c_start_read_bytes(GeniI2c *g, const UINT8 *bytes, UINT32 length, UINT32 read_length)
{
    if (g->phase != GeniIdle || !length || length > 4 || !read_length || read_length > 4) return -1;
    g->reading = 1; g->rx_length = (UINT8)read_length; g->error = GeniOk;
    write_command(g, bytes, length, 1);
    return 0;
}

INT32 geni_i2c_start_write_buffer(GeniI2c *g, const UINT8 *bytes, UINT32 length)
{
    if (g->phase != GeniIdle || !bytes || !length) return -1;
    g->reading = 0; g->error = GeniOk;
    g->tx_buffer = bytes; g->tx_done = 0;
    g->tx_words = 0;
    g->length = length;
    g->hold = 0;
    wr(g, GENI_TX_LEN, length);
    wr(g, GENI_M_CMD0, (GENI_OP_WRITE << 27) | ((UINT32)g->address << 9));
    wr(g, GENI_TX_WATERMARK, 1);
    g->phase = GeniTxWait;
    return 0;
}

INT32 geni_i2c_start_read_buffer(GeniI2c *g, const UINT8 *command, UINT32 command_length, UINT8 *buffer, UINT32 length)
{
    if (g->phase != GeniIdle || !command || !command_length || command_length > 8 || !buffer || !length) return -1;
    g->reading = 1; g->error = GeniOk;
    g->rx_buffer = buffer; g->rx_done = 0; g->rx_total = length;
    write_command(g, command, command_length, 1);
    return 0;
}

/* Fills the free TX FIFO words (a watermark event that finds the FIFO full writes nothing); the last word in ends the TX wait. */
static void feed(GeniI2c *g)
{
    const UINT32 used = GENI_TX_FIFO_WORDS(rd(g, GENI_TX_FIFO_STATUS));
    UINT32 room = used < g->tx_fifo_words ? g->tx_fifo_words - used : 0;
    while (room && g->tx_done < g->length) {
        UINT32 word = 0;
        for (UINTN k = 0; k < 4 && g->tx_done < g->length; ++k) word |= (UINT32)g->tx_buffer[g->tx_done++] << (8 * k);
        wr(g, GENI_TX_FIFO, word);
        --room;
    }
    if (g->tx_done == g->length) {
        wr(g, GENI_TX_WATERMARK, 0);
        g->phase = GeniWriteDone;
    }
}

/* Empties the RX FIFO into the read buffer; words past the requested length are dropped. */
static void drain(GeniI2c *g)
{
    for (UINT32 words = GENI_RX_FIFO_WORDS(rd(g, GENI_RX_FIFO_STATUS)); words; --words) {
        const UINT32 word = rd(g, GENI_RX_FIFO);
        for (UINTN k = 0; k < 4 && g->rx_buffer && g->rx_done < g->rx_total; ++k) g->rx_buffer[g->rx_done++] = (UINT8)(word >> (8 * k));
    }
}

static INT32 finish(GeniI2c *g, INT32 error, UINT32 status)
{
    g->phase = GeniIdle;
    wr(g, GENI_TX_WATERMARK, 0);
    if (g->rx_buffer) {
        /* A failed or cancelled read can leave words behind; the next transfer must not take them. */
        if (error) {UINT8 *keep = g->rx_buffer; g->rx_buffer = 0; drain(g); g->rx_buffer = keep;}
        wr(g, GENI_M_IRQ_EN, GENI_M_IRQ_WANTED);
    }
    g->tx_buffer = 0; g->rx_buffer = 0;
    if (!error) {g->done++; return GeniDone;}
    g->error = (UINT8)error;
    g->error_status = status;
    g->failed++;
    return GeniFailed;
}

INT32 geni_i2c_event(GeniI2c *g, UINT32 status)
{
    if (!status) return GeniPending;
    switch (g->phase) {
    case GeniIdle:
        g->stray++;
        return GeniPending;
    case GeniCancelling:
        if (status & GENI_M_CMD_CANCEL) return finish(g, GeniErrTimeout, g->error_status);
        return GeniPending;
    case GeniAborting:
        if (status & GENI_M_CMD_ABORT) return finish(g, GeniErrTimeout, g->error_status);
        return GeniPending;
    default:
        break;
    }
    /* A failed command also ends with CMD_DONE; the error bits decide. */
    if (status & GENI_M_ERRORS) return finish(g, GeniErrBus, status);
    if (g->phase == GeniTxWait) {
        if ((status & GENI_M_TX_WATERMARK) && g->tx_buffer) feed(g);
        else if (status & GENI_M_TX_WATERMARK) {
            for (UINTN i = 0; i < g->tx_words; ++i) wr(g, GENI_TX_FIFO, g->tx[i]);
            wr(g, GENI_TX_WATERMARK, 0);
            g->phase = GeniWriteDone;
        }
        if (!(status & GENI_M_CMD_DONE)) return GeniPending;
        if (g->phase == GeniTxWait) return finish(g, GeniErrState, status);  /* done before the data went in */
    }
    if (g->phase == GeniReadDone && g->rx_buffer) {
        drain(g);
        if (!(status & GENI_M_CMD_DONE)) return GeniPending;
        drain(g);   /* the last words can land after the status was read */
        return g->rx_done == g->rx_total ? finish(g, GeniOk, 0) : finish(g, GeniErrNoData, status);
    }
    if (!(status & GENI_M_CMD_DONE)) return GeniPending;
    if (g->phase == GeniWriteDone) {
        if (!g->reading) return finish(g, GeniOk, 0);
        if (g->rx_buffer) {
            const UINT32 mark = g->rx_fifo_words > 1 ? g->rx_fifo_words - 1 : 1;
            wr(g, GENI_RX_WATERMARK, mark);
            wr(g, GENI_RX_RFR_WATERMARK, g->rx_fifo_words);
            wr(g, GENI_M_IRQ_EN, GENI_M_IRQ_WANTED | GENI_M_RX_WATERMARK | GENI_M_RX_LAST);
            wr(g, GENI_RX_LEN, g->rx_total);
        } else wr(g, GENI_RX_LEN, g->rx_length);
        wr(g, GENI_M_CMD0, (GENI_OP_READ << 27) | ((UINT32)g->address << 9));
        g->phase = GeniReadDone;
        return GeniPending;
    }
    /* GeniReadDone */
    if (!(rd(g, GENI_RX_FIFO_STATUS) & 0x1ffffffu)) return finish(g, GeniErrNoData, status);
    g->rx = rd(g, GENI_RX_FIFO);
    g->data = (UINT8)g->rx;
    return finish(g, GeniOk, 0);
}

INT32 geni_i2c_poll(GeniI2c *g)
{
    const UINT32 status = rd(g, GENI_M_IRQ_STATUS);
    if (status) wr(g, GENI_M_IRQ_CLEAR, status);
    return g->phase == GeniIdle ? GeniPending : geni_i2c_event(g, status);
}

INT32 geni_i2c_timeout(GeniI2c *g)
{
    switch (g->phase) {
    case GeniIdle:
        return GeniPending;
    case GeniCancelling:
        wr(g, GENI_M_CMD_CTRL, GENI_CMD_CTRL_ABORT);
        g->phase = GeniAborting;
        return GeniPending;
    case GeniAborting:
        return finish(g, GeniErrTimeout, g->error_status);
    default:
        g->timeouts++;
        g->error_status = rd(g, GENI_M_IRQ_STATUS);
        wr(g, GENI_TX_WATERMARK, 0);
        wr(g, GENI_M_CMD_CTRL, GENI_CMD_CTRL_CANCEL);
        g->phase = GeniCancelling;
        return GeniPending;
    }
}

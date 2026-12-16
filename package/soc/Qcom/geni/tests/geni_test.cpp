// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for package/soc/Qcom/geni: QcomGeniSe (the shared SE core), QcomGeniI2c + QcomGeniI2cBus
// (the I2C state machine and the synchronous transaction layer the three board drivers used to
// duplicate) and QcomGeniSpi (the FIFO/SE-DMA master), all against one register-level model of a
// GENI serial engine in FIFO mode.
//
// The model is derived from the documented register behaviour and from this tree's own register
// sequences (UniXNU/drivers/QcomGeniSpi/Test/geni-spi.c is the ancestor of the SPI half); it is
// not hardware. It executes the command word the way the firmware would: it takes TX bytes out of
// the FIFO a word at a time, shifts a byte through a slave function per clock, assembles RX words,
// raises the TX/RX watermark, last and done interrupts, and honours cancel/abort with or without
// acknowledging them (which is what the recovery paths must cope with).
//
// Four device shapes are covered end to end through QcomGeniI2cBus: KTZ8866 (8-bit register +
// 8-bit value), BQ27Z561 (8-bit register + 16-bit little-endian word), CS35L41 (4-byte big-endian
// register + 8-byte write / 4-byte read) and a long buffered read.
#include "QcomGeniSe.h"
#include "QcomGeniI2c.h"
#include "QcomGeniI2cBus.h"
#include "QcomGeniSpi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned gChecks;

static void fail(const char *what, int line)
{
    printf("FAIL geni_test.cpp:%d: %s\n", line, what);
    exit(1);
}

#define CHECK(c)                       \
    do {                               \
        ++gChecks;                     \
        if (!(c)) fail(#c, __LINE__);  \
    } while (0)

#define FIFO_DEPTH 16u
#define RXQ_WORDS 4096u

struct Sim {
    UINT32 reg[0x1000 / 4];
    UINT32 wrapVer, hwParam0, hwParam1, fwRev, ifDisable;
    // Command engine.
    UINT32 txq[FIFO_DEPTH + 8];
    UINT32 txn, txWordBytes;   // FIFO words queued; bytes already taken out of word 0
    UINT32 rxq[RXQ_WORDS];
    UINT32 rxh, rxt;
    UINT32 curWord, curBytes, lastValid;
    INT32 active, txOps, rxOps;
    UINT32 txLeft, rxLeft, txTotal, rxTotal;
    UINT32 irq;
    INT32 stuck;        // engine ignores everything (no progress, no cancel ack)
    INT32 starve;       // drop this many TX FIFO words: the bytes never reach the slave
    INT32 injectError;  // raise CMD_OVERRUN on the next tick
    UINT32 writesCancel, writesAbort, fsmRst;
    UINT8 seenTx[8192];
    UINT32 seenN;
    UINT32 lastCmd0;
    UINT32 maxTxn;
    UINT32 pollReads;
    UINT32 irqClear;
    // SE DMA.
    UINT32 dmaTxLen, dmaRxLen, dmaTxStat, dmaRxStat;
    INT32 dmaTxSet, dmaRxSet, dmaShort;
};

static UINT8 slaveByte(UINT8 in, UINT32 pos) { return (UINT8)((in ^ 0x5a) + (UINT8)pos); }

static void finishRxWord(Sim *m)
{
    m->rxq[m->rxt++ % RXQ_WORDS] = m->curWord;
    m->curWord = 0;
    m->curBytes = 0;
}

/* One poll of the model: the slave shifts up to 8 bytes, then the status latches are recomputed. */
static void tick(Sim *m)
{
    ++m->pollReads;
    if (!m->active || m->stuck) return;
    if (m->injectError) {
        m->irq |= QCOM_GENI_M_CMD_OVERRUN_EN;
        return;
    }
    for (UINT32 k = 0; k < 8; ++k) {
        UINT32 in = 0;
        if (m->txOps) {
            if (m->txLeft == 0) break;
            if (m->txn == 0) break;   // underrun: the firmware waits for the CPU
            const UINT32 word = m->txq[0];
            in = word & 0xffu;
            m->txq[0] = word >> 8;
            m->txLeft--;
            m->seenTx[m->seenN++ % sizeof m->seenTx] = (UINT8)in;
            // One FIFO word carries four 8-bit packed bytes; a short final word ends early.
            if (++m->txWordBytes == 4u || m->txLeft == 0) {
                for (UINT32 i = 1; i < m->txn; ++i) m->txq[i - 1] = m->txq[i];
                m->txn--;
                m->txWordBytes = 0;
            }
        } else if (m->rxLeft == 0) {
            break;
        }
        if (m->rxOps) {
            if (m->rxLeft == 0) break;
            const UINT8 out = slaveByte((UINT8)in, m->rxTotal - m->rxLeft);
            m->curWord |= (UINT32)out << (8 * m->curBytes);
            m->curBytes++;
            m->rxLeft--;
            if (m->curBytes == 4) finishRxWord(m);
            if (m->rxLeft == 0) {
                m->lastValid = m->curBytes;
                if (m->curBytes) finishRxWord(m);
                m->irq |= QCOM_GENI_M_RX_FIFO_LAST_EN;
            }
        }
    }
    const UINT32 rxWords = m->rxt - m->rxh;
    const UINT32 wm = m->reg[SE_GENI_RX_WATERMARK_REG / 4];
    if (wm && rxWords >= wm) m->irq |= QCOM_GENI_M_RX_FIFO_WATERMARK_EN;
    const UINT32 txWm = m->reg[SE_GENI_TX_WATERMARK_REG / 4];
    if (m->txOps && txWm && m->txn <= txWm) m->irq |= QCOM_GENI_M_TX_FIFO_WATERMARK_EN;
    if ((!m->txOps || m->txLeft == 0) && (!m->rxOps || m->rxLeft == 0)) {
        m->irq |= QCOM_GENI_M_CMD_DONE_EN;
        m->active = 0;
    }
}

/* SE DMA: once the command word and every requested direction's LEN are in, the engine exchanges
 * the bytes between the buffers the pointer registers name (the test uses host VA as a bus
 * address). dmaShort leaves the last byte untouched, which is what the canary is for. */
static void dmaMaybeRun(Sim *m)
{
    if (!m->active || !(m->reg[SE_GENI_DMA_MODE_EN / 4] & QCOM_GENI_DMA_MODE_EN)) return;
    if ((m->txOps && !m->dmaTxSet) || (m->rxOps && !m->dmaRxSet)) return;
    if (m->stuck) return;
    if (m->injectError) {
        if (m->txOps) m->dmaTxStat |= QCOM_GENI_DMA_AHB_ERR;
        if (m->rxOps) m->dmaRxStat |= QCOM_GENI_DMA_AHB_ERR;
        return;
    }
    UINT8 *txp = (UINT8 *)(uintptr_t)(((UINT64)m->reg[SE_DMA_TX_PTR_H / 4] << 32) |
                                     m->reg[SE_DMA_TX_PTR_L / 4]);
    UINT8 *rxp = (UINT8 *)(uintptr_t)(((UINT64)m->reg[SE_DMA_RX_PTR_H / 4] << 32) |
                                     m->reg[SE_DMA_RX_PTR_L / 4]);
    const UINT32 n = m->txOps ? m->dmaTxLen : m->dmaRxLen;
    if (m->txOps) {
        CHECK(m->txOps && m->reg[SE_DMA_TX_ATTR / 4] == QCOM_GENI_DMA_TX_ATTR_EOT_BUF);
        CHECK(n <= m->reg[SE_DMA_RX_LEN / 4] || !m->rxOps);
    }
    const UINT32 written = (m->rxOps && m->dmaShort && n) ? n - 1u : n;
    for (UINT32 i = 0; i < n; ++i) {
        const UINT8 in = m->txOps ? txp[i] : 0;
        if (m->txOps) m->seenTx[m->seenN++ % sizeof m->seenTx] = in;
        if (m->rxOps && i < written) rxp[i] = slaveByte(in, i);
    }
    if (m->txOps) m->dmaTxStat |= QCOM_GENI_DMA_DONE;
    if (m->rxOps) m->dmaRxStat |= QCOM_GENI_DMA_DONE;
    m->active = 0;
}

static UINT32 simRead(void *ctx, UINT32 off)
{
    Sim *m = (Sim *)ctx;
    switch (off) {
    case SE_GENI_FW_REVISION: return m->fwRev;
    case SE_GENI_IF_DISABLE: return m->ifDisable;
    case SE_GENI_HW_PARAM_0: return m->hwParam0;
    case SE_GENI_HW_PARAM_1: return m->hwParam1;
    case SE_GENI_STATUS: return m->active ? QCOM_GENI_SPI_STATUS_M_ACTIVE : 0u;
    case SE_GENI_M_IRQ_STATUS: tick(m); return m->irq;
    case SE_GENI_RX_FIFO_STATUS: {
        const UINT32 words = m->rxt - m->rxh;
        UINT32 st = words;
        if ((m->irq & QCOM_GENI_M_RX_FIFO_LAST_EN) && words <= 1)
            st |= QCOM_GENI_RX_FIFO_LAST | (m->lastValid << QCOM_GENI_RX_FIFO_LAST_VALID_SHIFT);
        return st;
    }
    case SE_GENI_TX_FIFO_STATUS: return m->txn;
    case SE_GENI_RX_FIFOn: return m->rxh < m->rxt ? m->rxq[m->rxh++ % RXQ_WORDS] : 0xdeadbeefu;
    case SE_DMA_TX_IRQ_STAT: return m->dmaTxStat;
    case SE_DMA_RX_IRQ_STAT: return m->dmaRxStat;
    case SE_DMA_TX_LEN_IN: return m->dmaTxLen;
    case SE_DMA_RX_LEN_IN: return m->dmaRxLen;
    default: return m->reg[off / 4];
    }
}

static void simWrite(void *ctx, UINT32 off, UINT32 v)
{
    Sim *m = (Sim *)ctx;
    switch (off) {
    case SE_GENI_M_IRQ_CLEAR: m->irqClear = v; m->irq &= ~v; return;
    case SE_GENI_M_CMD_CTRL_REG:
        m->reg[SE_GENI_M_CMD_CTRL_REG / 4] = v;
        if (v & QCOM_GENI_M_CMD_CANCEL) {
            m->writesCancel++;
            if (!m->stuck) m->irq |= QCOM_GENI_M_CMD_CANCEL_EN;   // a stuck engine ignores it
        }
        if (v & QCOM_GENI_M_CMD_ABORT) {
            m->writesAbort++;
            m->irq |= QCOM_GENI_M_CMD_ABORT_EN;
            m->active = 0;
        }
        return;
    case SE_GENI_TX_FIFOn:
        if (m->starve > 0) { --m->starve; return; }               // the word is lost on the bus
        if (m->txn >= FIFO_DEPTH) { m->irq |= QCOM_GENI_M_TX_FIFO_WR_ERR_EN; return; }
        m->txq[m->txn++] = v;
        if (m->txn > m->maxTxn) m->maxTxn = m->txn;
        return;
    case SE_GENI_M_CMD0: {
        m->lastCmd0 = v;
        const UINT32 op = v >> QCOM_GENI_M_OPCODE_SHIFT;
        CHECK(op == QCOM_GENI_M_CMD_TX_ONLY || op == QCOM_GENI_M_CMD_RX_ONLY ||
              op == QCOM_GENI_M_CMD_TX_RX);
        CHECK(((v >> QCOM_GENI_I2C_ADDRESS_SHIFT) & 0x3ffu) <= 0x3ffu);
        m->txOps = (op == QCOM_GENI_M_CMD_TX_ONLY || op == QCOM_GENI_M_CMD_TX_RX);
        m->rxOps = (op == QCOM_GENI_M_CMD_RX_ONLY || op == QCOM_GENI_M_CMD_TX_RX);
        m->txTotal = m->txLeft = m->txOps ? m->reg[SE_GENI_TX_TRANS_LEN / 4] : 0;
        m->rxTotal = m->rxLeft = m->rxOps ? m->reg[SE_GENI_RX_TRANS_LEN / 4] : 0;
        m->active = 1;
        m->txn = 0;
        m->txWordBytes = 0;
        m->rxh = m->rxt = 0;
        m->curWord = m->curBytes = m->lastValid = 0;
        m->seenN = 0;
        m->dmaTxSet = m->dmaRxSet = 0;
        return;
    }
    case SE_DMA_TX_IRQ_CLR: m->dmaTxStat &= ~v; return;
    case SE_DMA_RX_IRQ_CLR: m->dmaRxStat &= ~v; return;
    case SE_DMA_TX_FSM_RST:
    case SE_DMA_RX_FSM_RST: m->fsmRst++; return;
    case SE_DMA_TX_LEN: m->dmaTxLen = v; m->dmaTxSet = 1; m->reg[off / 4] = v; dmaMaybeRun(m); return;
    case SE_DMA_RX_LEN: m->dmaRxLen = v; m->dmaRxSet = 1; m->reg[off / 4] = v; dmaMaybeRun(m); return;
    default: m->reg[off / 4] = v; return;
    }
}

static UINT32 wrapRead(void *ctx, UINT32 off)
{
    Sim *m = (Sim *)ctx;
    CHECK(off == QUPV3_HW_VER_REG);
    return m->wrapVer;
}

static void wrapWrite(void *ctx, UINT32 off, UINT32 v)
{
    (void)ctx; (void)off; (void)v;
    fail("the QUP wrapper must never be written", __LINE__);
}

/* A fresh engine: address 0x4000 of register file, FIFO 16 words x 32 bits, QUP v4 (8-bit depth
 * field), protocol chosen by the caller. */
static void simInit(Sim *m, UINT32 proto)
{
    memset(m, 0, sizeof *m);
    m->wrapVer = 0x40010000u;
    m->hwParam0 = (32u << 24) | (FIFO_DEPTH << 16);
    m->hwParam1 = (32u << 24) | (FIFO_DEPTH << 16);
    m->fwRev = proto << QCOM_GENI_FW_PROTO_SHIFT;
    m->reg[SE_GENI_SER_M_CLK_CFG / 4] = 1u;              // the boot loader already clocked it
    m->reg[SE_I2C_SCL_COUNTERS / 4] = 0x702818u;         // and set the 400 kHz SCL timing
    m->reg[SE_DMA_GENERAL_CFG / 4] = 0;
}

static QcomGeniIo ioFor(Sim *m)
{
    QcomGeniIo io = {m, simRead, simWrite};
    return io;
}

static void i2cModel(Sim *m, QcomGeniI2c *g, QcomGeniIo *io)
{
    simInit(m, QCOM_GENI_PROTO_I2C);
    *io = ioFor(m);
    CHECK(qcom_geni_i2c_prepare(g, io, 0x11u, NULL) == 0);
}

/* ---------------------------------------------------------------------------------------------
 * A. The shared SE core
 * ------------------------------------------------------------------------------------------- */
static void testSeCore(void)
{
    Sim m;
    QcomGeniIo io;
    simInit(&m, QCOM_GENI_PROTO_I2C);
    io = ioFor(&m);

    CHECK(qcom_geni_se_get_proto(&io) == QCOM_GENI_PROTO_I2C);
    m.fwRev = QCOM_GENI_PROTO_SPI << QCOM_GENI_FW_PROTO_SHIFT;
    CHECK(qcom_geni_se_get_proto(&io) == QCOM_GENI_PROTO_SPI);
    CHECK(qcomGeniSeProtoFromRevision(0x3u << 8) == 3u);
    // FIFO geometry, including the zero field that means "the smallest depth".
    CHECK(qcom_geni_se_get_tx_fifo_depth(&io) == FIFO_DEPTH);
    CHECK(qcom_geni_se_get_rx_fifo_depth(&io) == FIFO_DEPTH);
    CHECK(qcom_geni_se_get_tx_fifo_width(&io) == 32u);
    CHECK(qcom_geni_se_fifo_depth(0u, 0x3f0000u) == QCOM_GENI_FIFO_DEFAULT_DEPTH);
    CHECK(qcom_geni_se_fifo_depth(0xff0000u, 0xff0000u) == 0xffu);

    // io_init: the QUP defaults, the caller's interrupt line, and nothing else in SE_IRQ_EN.
    m.reg[SE_IRQ_EN / 4] = QCOM_GENI_IRQ_DMA_TX_EN;
    qcom_geni_se_io_init(&io, QCOM_GENI_IRQ_M_EN);
    CHECK(m.reg[SE_GENI_CGC_CTRL / 4] == QCOM_GENI_DEFAULT_CGC_EN);
    CHECK(m.reg[SE_DMA_GENERAL_CFG / 4] == 0xfu);
    CHECK(m.reg[SE_GENI_OUTPUT_CTRL / 4] == QCOM_GENI_DEFAULT_IO_OUTPUT_CTRL);
    CHECK(m.reg[SE_GENI_FORCE_DEFAULT / 4] == QCOM_GENI_FORCE_DEFAULT);
    CHECK(m.reg[SE_GSI_EVENT_EN / 4] == 0u);
    CHECK(m.reg[SE_IRQ_EN / 4] == (QCOM_GENI_IRQ_DMA_TX_EN | QCOM_GENI_IRQ_M_EN));
    // irqEn == 0 leaves the line enables alone.
    qcom_geni_se_io_init(&io, 0u);
    CHECK(m.reg[SE_IRQ_EN / 4] == (QCOM_GENI_IRQ_DMA_TX_EN | QCOM_GENI_IRQ_M_EN));

    // select_fifo: the four FIFO sources, the slave done bit, DMA mode off; a UART keeps its own.
    m.reg[SE_GENI_M_IRQ_EN / 4] = 0;
    m.reg[SE_GENI_S_IRQ_EN / 4] = 0;
    m.reg[SE_GENI_DMA_MODE_EN / 4] = QCOM_GENI_DMA_MODE_EN;
    qcom_geni_se_select_fifo(&io, QCOM_GENI_PROTO_SPI);
    CHECK(m.reg[SE_GENI_M_IRQ_EN / 4] == QCOM_GENI_M_FIFO_IRQ_EN);
    CHECK(m.reg[SE_GENI_S_IRQ_EN / 4] == QCOM_GENI_S_CMD_DONE_EN);
    CHECK(m.reg[SE_GENI_DMA_MODE_EN / 4] == 0u);
    m.reg[SE_GENI_M_IRQ_EN / 4] = 0;
    m.reg[SE_GENI_S_IRQ_EN / 4] = 0;
    m.reg[SE_GENI_DMA_MODE_EN / 4] = QCOM_GENI_DMA_MODE_EN;
    qcom_geni_se_select_fifo(&io, QCOM_GENI_PROTO_UART);
    CHECK(m.reg[SE_GENI_M_IRQ_EN / 4] == 0u);
    CHECK(m.reg[SE_GENI_S_IRQ_EN / 4] == 0u);
    CHECK(m.reg[SE_GENI_DMA_MODE_EN / 4] == 0u);

    // irq_clear: every latch the engine owns, master and slave side.
    m.irqClear = 0;
    m.reg[SE_GENI_S_IRQ_CLEAR / 4] = 0;
    m.reg[SE_GSI_EVENT_EN / 4] = 0xffu;
    qcom_geni_se_irq_clear(&io);
    CHECK(m.irqClear == 0xffffffffu);
    CHECK(m.reg[SE_GENI_S_IRQ_CLEAR / 4] == 0xffffffffu);
    CHECK(m.reg[SE_GSI_EVENT_EN / 4] == 0u);

    // Packing: the same 8-bit/4-per-word vector pair the I2C core and the legacy drivers program.
    qcom_geni_se_config_packing(&io, 8u, 4u, TRUE);
    CHECK(m.reg[SE_GENI_TX_PACKING_CFG0 / 4] == 0x7f8feu);
    CHECK(m.reg[SE_GENI_TX_PACKING_CFG1 / 4] == 0xffefeu);
    CHECK(m.reg[SE_GENI_RX_PACKING_CFG0 / 4] == 0x7f8feu);
    CHECK(m.reg[SE_GENI_RX_PACKING_CFG1 / 4] == 0xffefeu);
    CHECK(m.reg[SE_GENI_BYTE_GRAN / 4] == 0u);
    // LSB-first reverses the start-bit walk.
    qcom_geni_se_config_packing(&io, 8u, 4u, FALSE);
    CHECK(m.reg[SE_GENI_TX_PACKING_CFG0 / 4] == 0x4380eu);
    CHECK(m.reg[SE_GENI_TX_PACKING_CFG1 / 4] == 0xc3e0eu);
    // 32-bit words: byte granularity 2, one vector.
    qcom_geni_se_config_packing(&io, 32u, 1u, TRUE);
    CHECK(m.reg[SE_GENI_BYTE_GRAN / 4] == 2u);
    // Four vectors fill both registers; the stop bit rides in the fourth (CFG1 bit 10).
    CHECK((m.reg[SE_GENI_TX_PACKING_CFG1 / 4] &
           (QCOM_GENI_PACK_STOP << QCOM_GENI_PACK_VECTOR_SHIFT)) != 0u);
    // A zero word size or an over-long vector list is refused without touching the registers.
    m.reg[SE_GENI_TX_PACKING_CFG0 / 4] = 0x1234u;
    qcom_geni_se_config_packing(&io, 0u, 4u, TRUE);
    CHECK(m.reg[SE_GENI_TX_PACKING_CFG0 / 4] == 0x1234u);

    // Doorbells and their acknowledgement bits.
    m.reg[SE_GENI_M_CMD_CTRL_REG / 4] = 0;
    qcom_geni_se_cancel_m_cmd(&io);
    CHECK(m.reg[SE_GENI_M_CMD_CTRL_REG / 4] == QCOM_GENI_M_CMD_CANCEL);
    qcom_geni_se_abort_m_cmd(&io);
    CHECK(m.reg[SE_GENI_M_CMD_CTRL_REG / 4] == QCOM_GENI_M_CMD_ABORT);
    CHECK(qcomGeniSeCmdAck(QCOM_GENI_M_CMD_CANCEL_EN, FALSE) == TRUE);
    CHECK(qcomGeniSeCmdAck(QCOM_GENI_M_CMD_ABORT_EN, TRUE) == TRUE);
    CHECK(qcomGeniSeCmdAck(QCOM_GENI_M_CMD_DONE_EN, TRUE) == TRUE);
    CHECK(qcomGeniSeCmdAck(QCOM_GENI_M_TX_FIFO_WATERMARK_EN, FALSE) == FALSE);
}

/* ---------------------------------------------------------------------------------------------
 * B. The I2C state machine (non-blocking, exactly as Backlight/GeniI2c.c)
 * ------------------------------------------------------------------------------------------- */
static INT32 pump(QcomGeniI2c *g, UINT32 budget)
{
    for (UINT32 i = 0; i < budget; ++i) {
        const INT32 r = qcom_geni_i2c_poll(g);
        if (r != QcomGeniI2cPending) return r;
        if (!qcom_geni_i2c_busy(g)) return QcomGeniI2cDone;
    }
    return QcomGeniI2cPending;
}

static void testI2cStateMachine(void)
{
    Sim m;
    QcomGeniI2c g;
    QcomGeniIo io;
    UINT32 config = 0;

    // prepare: an engine that is not I2C, has its FIFO interface off, no clock, or no SCL timing.
    simInit(&m, QCOM_GENI_PROTO_SPI);
    io = ioFor(&m);
    CHECK(qcom_geni_i2c_prepare(&g, &io, 0x11u, &config) == -1);
    CHECK((config >> 24) == QCOM_GENI_PROTO_SPI);
    simInit(&m, QCOM_GENI_PROTO_I2C);
    io = ioFor(&m);
    m.ifDisable = 1;
    CHECK(qcom_geni_i2c_prepare(&g, &io, 0x11u, NULL) == -1);
    simInit(&m, QCOM_GENI_PROTO_I2C);
    io = ioFor(&m);
    m.reg[SE_GENI_SER_M_CLK_CFG / 4] = 0;
    CHECK(qcom_geni_i2c_prepare(&g, &io, 0x11u, NULL) == -1);
    simInit(&m, QCOM_GENI_PROTO_I2C);
    io = ioFor(&m);
    m.reg[SE_I2C_SCL_COUNTERS / 4] = 0;
    CHECK(qcom_geni_i2c_prepare(&g, &io, 0x11u, NULL) == -1);

    // prepare: register image. FIFO mode, 8-bit packing four to a word, the IRQ set this core owns.
    i2cModel(&m, &g, &io);
    CHECK(g.phase == QcomGeniI2cIdle && g.address == 0x11u);
    CHECK(g.txFifoWords == FIFO_DEPTH && g.rxFifoWords == FIFO_DEPTH);
    CHECK(m.reg[SE_GENI_DMA_MODE_EN / 4] == 0u);
    CHECK(m.reg[SE_GENI_TX_PACKING_CFG0 / 4] == 0x7f8feu);
    CHECK(m.reg[SE_GENI_M_IRQ_EN / 4] == QCOM_GENI_I2C_M_IRQ_WANTED);
    CHECK((m.reg[SE_IRQ_EN / 4] & QCOM_GENI_IRQ_M_EN) != 0u);
    CHECK(m.irqClear == 0xffffffffu);
    CHECK(qcom_geni_i2c_busy(&g) == FALSE);

    // 8+8 register write (KTZ8866 shape): one 2-byte command, address in the command word.
    CHECK(qcom_geni_i2c_start_write(&g, 0x0au, 0x4fu) == 0);
    CHECK(g.phase == QcomGeniI2cTxWait);
    CHECK((m.lastCmd0 >> QCOM_GENI_M_OPCODE_SHIFT) == QCOM_GENI_I2C_OP_WRITE);
    CHECK(((m.lastCmd0 >> QCOM_GENI_I2C_ADDRESS_SHIFT) & 0x3ffu) == 0x11u);
    CHECK(m.reg[SE_GENI_TX_TRANS_LEN / 4] == 2u);
    CHECK(pump(&g, 64) == QcomGeniI2cDone);
    CHECK(g.done == 1u && g.failed == 0u);
    CHECK(m.seenN == 2u && m.seenTx[0] == 0x0au && m.seenTx[1] == 0x4fu);

    // A second start while busy is refused.
    CHECK(qcom_geni_i2c_start_write(&g, 1u, 2u) == 0);
    CHECK(qcom_geni_i2c_start_write(&g, 1u, 2u) == -1);
    CHECK(qcom_geni_i2c_start_read(&g, 1u) == -1);
    CHECK(qcom_geni_i2c_start_write_bytes(&g, (const UINT8 *)"ab", 2u) == -1);
    CHECK(qcom_geni_i2c_start_read_bytes(&g, (const UINT8 *)"a", 1u, 1u) == -1);
    CHECK(qcom_geni_i2c_start_write_buffer(&g, (const UINT8 *)"ab", 2u) == -1);
    CHECK(qcom_geni_i2c_start_read_buffer(&g, (const UINT8 *)"a", 1u, (UINT8 *)"b", 1u) == -1);
    CHECK(pump(&g, 64) == QcomGeniI2cDone);

    // 8+8 register read: a 1-byte command holding the stop condition, then a 1-byte read.
    m.irq = 0;
    CHECK(qcom_geni_i2c_start_read(&g, 0x08u) == 0);
    CHECK(g.phase == QcomGeniI2cTxWait);
    CHECK(pump(&g, 64) == QcomGeniI2cDone);
    CHECK(m.lastCmd0 >> QCOM_GENI_M_OPCODE_SHIFT == QCOM_GENI_I2C_OP_READ);
    CHECK(g.data == slaveByte(0, 0));
    CHECK(g.rx == (UINT32)slaveByte(0, 0));

    // 4-byte command + 2-byte read (BQ27Z561 shape through the non-buffered form).
    {
        const UINT8 cmd[1] = {0x08u};
        CHECK(qcom_geni_i2c_start_read_bytes(&g, cmd, 1u, 2u) == 0);
        CHECK(pump(&g, 64) == QcomGeniI2cDone);
        CHECK(qcomGeniI2cRx16(&g) == (UINT16)(slaveByte(0, 0) | (slaveByte(0, 1) << 8)));
        CHECK(g.rxLength == 2u);
    }
    // Multi-byte write (up to 8) and its refusal past 8.
    {
        const UINT8 frame[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        CHECK(qcom_geni_i2c_start_write_bytes(&g, frame, 8u) == 0);
        CHECK(pump(&g, 64) == QcomGeniI2cDone);
        CHECK(m.seenN == 8u && memcmp(m.seenTx, frame, 8) == 0);
        CHECK(qcom_geni_i2c_start_write_bytes(&g, frame, 9u) == -1);
        CHECK(qcom_geni_i2c_start_read_bytes(&g, frame, 5u, 1u) == -1);
        CHECK(qcom_geni_i2c_start_read_bytes(&g, frame, 1u, 5u) == -1);
        CHECK(qcom_geni_i2c_start_write_buffer(&g, NULL, 1u) == -1);
        CHECK(qcom_geni_i2c_start_write_buffer(&g, frame, 0u) == -1);
        CHECK(qcom_geni_i2c_start_read_buffer(&g, NULL, 1u, (UINT8 *)frame, 1u) == -1);
        CHECK(qcom_geni_i2c_start_read_buffer(&g, frame, 9u, (UINT8 *)frame, 1u) == -1);
        CHECK(qcom_geni_i2c_start_read_buffer(&g, frame, 1u, NULL, 1u) == -1);
        CHECK(qcom_geni_i2c_start_read_buffer(&g, frame, 1u, (UINT8 *)frame, 0u) == -1);
    }

    // Buffered read longer than one FIFO word: RX watermark + last, all bytes in order.
    {
        UINT8 data[70];
        UINT8 cmd[4] = {0, 0, 0, 0x5c};
        memset(data, 0, sizeof data);
        CHECK(qcom_geni_i2c_start_read_buffer(&g, cmd, 4u, data, sizeof data) == 0);
        CHECK(pump(&g, 4096) == QcomGeniI2cDone);
        for (UINT32 i = 0; i < sizeof data; ++i) CHECK(data[i] == slaveByte(0, i));
        CHECK((m.reg[SE_GENI_M_IRQ_EN / 4] & QCOM_GENI_M_RX_FIFO_WATERMARK_EN) == 0u);
        CHECK(m.reg[SE_GENI_M_IRQ_EN / 4] == QCOM_GENI_I2C_M_IRQ_WANTED);
    }
    // Buffered write of 100 bytes: the TX watermark feeds the FIFO in word-sized helpings.
    {
        UINT8 frame[100];
        for (UINT32 i = 0; i < sizeof frame; ++i) frame[i] = (UINT8)(i * 3u + 1u);
        CHECK(qcom_geni_i2c_start_write_buffer(&g, frame, sizeof frame) == 0);
        CHECK(pump(&g, 4096) == QcomGeniI2cDone);
        CHECK(m.seenN == sizeof frame && memcmp(m.seenTx, frame, sizeof frame) == 0);
        CHECK(m.maxTxn <= FIFO_DEPTH);
    }

    // A NACK-class error bit ends the transfer as a bus failure and keeps the status.
    m.injectError = 1;
    CHECK(qcom_geni_i2c_start_write(&g, 0x0au, 1u) == 0);
    CHECK(pump(&g, 64) == QcomGeniI2cFailed);
    CHECK(g.error == QcomGeniI2cErrBus);
    CHECK((g.errorStatus & QCOM_GENI_I2C_M_ERRORS) != 0u);
    CHECK(g.failed == 1u && g.phase == QcomGeniI2cIdle);
    m.injectError = 0;

    // Status bits arriving while idle are counted, not acted on.
    {
        const UINT32 strayBefore = g.stray;
        CHECK(qcom_geni_i2c_event(&g, QCOM_GENI_M_CMD_DONE_EN) == QcomGeniI2cPending);
        CHECK(g.stray == strayBefore + 1u);
        CHECK(qcom_geni_i2c_event(&g, 0) == QcomGeniI2cPending);
    }

    // A stuck engine: cancel, then abort, then give up -- all through the non-blocking steps.
    m.stuck = 1;
    m.writesCancel = m.writesAbort = 0;
    CHECK(qcom_geni_i2c_start_write(&g, 0x0au, 1u) == 0);
    CHECK(qcom_geni_i2c_poll(&g) == QcomGeniI2cPending);
    CHECK(g.phase == QcomGeniI2cTxWait);
    CHECK(qcom_geni_i2c_timeout(&g) == QcomGeniI2cPending);
    CHECK(g.phase == QcomGeniI2cCancelling && g.timeouts == 1u && m.writesCancel == 1u);
    CHECK(qcom_geni_i2c_poll(&g) == QcomGeniI2cPending);       // cancel never acknowledged
    CHECK(qcom_geni_i2c_timeout(&g) == QcomGeniI2cPending);
    CHECK(g.phase == QcomGeniI2cAborting && m.writesAbort == 1u);
    CHECK((m.irq & QCOM_GENI_M_CMD_ABORT_EN) != 0u);
    CHECK(qcom_geni_i2c_poll(&g) == QcomGeniI2cFailed);
    CHECK(g.error == QcomGeniI2cErrTimeout && g.phase == QcomGeniI2cIdle);
    CHECK(qcom_geni_i2c_timeout(&g) == QcomGeniI2cPending);    // idle: nothing to do
    m.stuck = 0;
    m.irq = 0;

    // Recovery works: the next transfer on the same engine completes.
    CHECK(qcom_geni_i2c_start_write(&g, 0x0au, 0x11u) == 0);
    CHECK(pump(&g, 64) == QcomGeniI2cDone);
}

/* ---------------------------------------------------------------------------------------------
 * C. The synchronous transaction layer, over the three device shapes
 * ------------------------------------------------------------------------------------------- */
static void testI2cBus(void)
{
    Sim m;
    QcomGeniI2cBus bus;
    QcomGeniI2cBusConfig cfg = QCOM_I2C_BUS_CONFIG_INIT;
    QcomGeniIo io;

    // Refusals before anything is mapped.
    CHECK(qcom_i2c_bus_init(NULL, NULL, NULL) == QCOM_I2C_ERR_PARAM);
    simInit(&m, QCOM_GENI_PROTO_SPI);
    io = ioFor(&m);
    CHECK(qcom_i2c_bus_init(&bus, &io, &cfg) == QCOM_I2C_ERR_PROTO);
    CHECK(qcom_i2c_bus_xfer(&bus, 0x11u, (const UINT8 *)"a", 1u, NULL, 0u) == QCOM_I2C_ERR_NOTREADY);
    CHECK(qcom_i2c_bus_quiesce(&bus) == QCOM_I2C_ERR_NOTREADY);
    CHECK(qcomI2cBusReady(&bus) == 0);

    // The 400 kHz fallback: an engine whose clock and SCL timing came back zero.
    simInit(&m, QCOM_GENI_PROTO_I2C);
    io = ioFor(&m);
    m.reg[SE_GENI_SER_M_CLK_CFG / 4] = 0;
    m.reg[SE_I2C_SCL_COUNTERS / 4] = 0;
    cfg.address = 0x11u;
    cfg.timeoutUs = 2000u;
    CHECK(qcom_i2c_bus_init(&bus, &io, &cfg) == QCOM_I2C_OK);
    CHECK(m.reg[SE_GENI_SER_M_CLK_CFG / 4] == QCOM_I2C_CLK_CFG_400K);
    CHECK(m.reg[SE_I2C_SCL_COUNTERS / 4] == QCOM_I2C_SCL_COUNTERS_400K);
    CHECK(bus.scl400k == QCOM_I2C_SCL_COUNTERS_400K && bus.timeoutUs == 2000u);
    CHECK(bus.protoClock >> 24 == QCOM_GENI_PROTO_I2C);
    CHECK(qcomI2cBusReady(&bus) == 1);
    CHECK(daguMmioLockHeld(&bus.lock) == FALSE);

    // An engine already clocked keeps its own timing.
    simInit(&m, QCOM_GENI_PROTO_I2C);
    io = ioFor(&m);
    m.reg[SE_I2C_SCL_COUNTERS / 4] = 0x123456u;
    CHECK(qcom_i2c_bus_init(&bus, &io, &cfg) == QCOM_I2C_OK);
    CHECK(m.reg[SE_I2C_SCL_COUNTERS / 4] == 0x123456u);

    // KTZ8866: 8-bit register, 8-bit value.
    CHECK(qcom_i2c_write_reg8(&bus, 0x11u, 0x08u, 0x4fu) == QCOM_I2C_OK);
    CHECK(m.seenN == 2u && m.seenTx[0] == 0x08u && m.seenTx[1] == 0x4fu);
    CHECK(((m.lastCmd0 >> QCOM_GENI_I2C_ADDRESS_SHIFT) & 0x3ffu) == 0x11u);
    {
        UINT8 value = 0;
        CHECK(qcom_i2c_read_reg8(&bus, 0x11u, 0x0fu, &value) == QCOM_I2C_OK);
        CHECK(value == slaveByte(0, 0));
        CHECK(qcom_i2c_read_reg8(&bus, 0x11u, 0x0fu, NULL) == QCOM_I2C_ERR_PARAM);
    }

    // BQ27Z561: 8-bit register, 16-bit little-endian word.
    {
        UINT16 word = 0;
        CHECK(qcom_i2c_read_reg16_le(&bus, 0x0bu, 0x08u, &word) == QCOM_I2C_OK);
        CHECK(word == (UINT16)(slaveByte(0, 0) | (slaveByte(0, 1) << 8)));
        CHECK(qcom_i2c_read_reg16_le(&bus, 0x0bu, 0x08u, NULL) == QCOM_I2C_ERR_PARAM);
    }

    // CS35L41: 4-byte big-endian address, 8-byte write, 4-byte read.
    {
        const UINT8 frame[8] = {0x00u, 0x00u, 0x00u, 0x5cu, 0xaau, 0xbbu, 0xccu, 0xddu};
        const UINT8 cmd[4] = {0x00u, 0x00u, 0x00u, 0x5cu};
        UINT8 data[4] = {0, 0, 0, 0};
        CHECK(qcom_i2c_write_raw(&bus, 0x40u, frame, sizeof frame) == QCOM_I2C_OK);
        CHECK(m.seenN == 8u && memcmp(m.seenTx, frame, 8) == 0);
        CHECK(((m.lastCmd0 >> QCOM_GENI_I2C_ADDRESS_SHIFT) & 0x3ffu) == 0x40u);
        CHECK(qcom_i2c_write_read(&bus, 0x40u, cmd, sizeof cmd, data, sizeof data) == QCOM_I2C_OK);
        for (UINT32 i = 0; i < 4u; ++i) CHECK(data[i] == slaveByte(0, i));
    }

    // The address belongs to the transaction: two devices on one engine, back to back.
    CHECK(qcom_i2c_write_reg8(&bus, 0x11u, 0x01u, 0x02u) == QCOM_I2C_OK);
    CHECK(((m.lastCmd0 >> QCOM_GENI_I2C_ADDRESS_SHIFT) & 0x3ffu) == 0x11u);
    CHECK(qcom_i2c_write_reg8(&bus, 0x6au, 0x03u, 0x04u) == QCOM_I2C_OK);
    CHECK(((m.lastCmd0 >> QCOM_GENI_I2C_ADDRESS_SHIFT) & 0x3ffu) == 0x6au);

    // A long buffered read: every byte in order, engine back to idle.
    {
        UINT8 data[128];
        const UINT8 cmd[1] = {0x30u};
        memset(data, 0, sizeof data);
        CHECK(qcom_i2c_bus_xfer(&bus, 0x11u, cmd, 1u, data, sizeof data) == QCOM_I2C_OK);
        for (UINT32 i = 0; i < sizeof data; ++i) CHECK(data[i] == slaveByte(0, i));
        CHECK(qcom_geni_i2c_busy(&bus.eng) == FALSE);
        CHECK(daguMmioLockHeld(&bus.lock) == FALSE);
    }

    // Argument guards.
    CHECK(qcom_i2c_bus_xfer(NULL, 0, (const UINT8 *)"a", 1u, NULL, 0u) == QCOM_I2C_ERR_NOTREADY);
    CHECK(qcom_i2c_bus_xfer(&bus, 0x11u, NULL, 1u, NULL, 0u) == QCOM_I2C_ERR_PARAM);
    CHECK(qcom_i2c_bus_xfer(&bus, 0x11u, (const UINT8 *)"a", 0u, NULL, 0u) == QCOM_I2C_ERR_PARAM);
    CHECK(qcom_i2c_bus_xfer(&bus, 0x11u, (const UINT8 *)"a", 1u, NULL, 1u) == QCOM_I2C_ERR_PARAM);
    {
        UINT8 frame[9] = {0};
        UINT8 data[2] = {0, 0};
        CHECK(qcom_i2c_bus_xfer(&bus, 0x11u, frame, 9u, data, 2u) == QCOM_I2C_ERR_PARAM);
        CHECK(qcom_i2c_bus_xfer(&bus, 0x11u, frame, QCOM_I2C_MAX_XFER_BYTES + 1u, NULL, 0u) ==
              QCOM_I2C_ERR_PARAM);
    }

    // An engine that stops answering: the transaction reports the deadline, runs cancel -> abort
    // and leaves the bus idle for the next caller.
    m.stuck = 1;
    m.writesCancel = m.writesAbort = 0;
    cfg.timeoutUs = 32u;
    CHECK(qcom_i2c_bus_init(&bus, &io, &cfg) == QCOM_I2C_OK);
    CHECK(qcom_i2c_write_reg8(&bus, 0x11u, 0x08u, 0x4fu) == QCOM_I2C_ERR_TIMEOUT);
    CHECK(m.writesCancel == 1u && m.writesAbort == 1u);
    CHECK(qcom_geni_i2c_busy(&bus.eng) == FALSE);
    CHECK(daguMmioLockHeld(&bus.lock) == FALSE);
    CHECK(bus.eng.timeouts == 1u);
    m.stuck = 0;
    m.irq = 0;
    CHECK(qcom_i2c_write_reg8(&bus, 0x11u, 0x08u, 0x4fu) == QCOM_I2C_OK);

    // A NACK-class engine error is reported as a bus error, not as a timeout.
    m.injectError = 1;
    CHECK(qcom_i2c_write_reg8(&bus, 0x11u, 0x08u, 0x4fu) == QCOM_I2C_ERR_BUS);
    m.injectError = 0;
    CHECK(qcom_geni_i2c_busy(&bus.eng) == FALSE);
    CHECK(qcom_i2c_write_reg8(&bus, 0x11u, 0x08u, 0x00u) == QCOM_I2C_OK);

    // An engine inherited mid-step: quiesce clears it.
    m.stuck = 1;
    (void)qcom_geni_i2c_start_write(&bus.eng, 0x01u, 0x02u);
    CHECK(qcom_geni_i2c_busy(&bus.eng) == TRUE);
    // The recovery itself succeeds (the abort is acknowledged), so quiesce reports OK even
    // though the transaction that got stuck did not.
    CHECK(qcom_i2c_bus_quiesce(&bus) == QCOM_I2C_OK);
    CHECK(qcom_geni_i2c_busy(&bus.eng) == FALSE);
    CHECK(daguMmioLockHeld(&bus.lock) == FALSE);
    m.stuck = 0;
    m.irq = 0;
    CHECK(qcom_i2c_bus_quiesce(&bus) == QCOM_I2C_OK);
    CHECK(qcom_geni_i2c_busy(&bus.eng) == FALSE);
}

/* ---------------------------------------------------------------------------------------------
 * D. The SPI master: init, clock, mode, PIO, SE DMA, underrun and canary
 * ------------------------------------------------------------------------------------------- */
static void spiMake(Sim *m, QcomGeniSpi *s)
{
    simInit(m, QCOM_GENI_PROTO_SPI);
    memset(s, 0, sizeof *s);
    s->se = ioFor(m);
    QcomGeniIo wr = {m, wrapRead, wrapWrite};
    s->wrapper = wr;
    s->pollLimit = 2000;
}

static struct {
    unsigned clean, cleanInval, inval;
} gCache;

static void cacheClean(void *c, void *v, UINTN l) { (void)c; (void)v; (void)l; ++gCache.clean; }
static void cacheCleanInval(void *c, void *v, UINTN l) { (void)c; (void)v; (void)l; ++gCache.cleanInval; }
static void cacheInval(void *c, void *v, UINTN l) { (void)c; (void)v; (void)l; ++gCache.inval; }

static void fillBytes(UINT8 *b, UINTN n, unsigned seed)
{
    for (UINTN i = 0; i < n; ++i) b[i] = (UINT8)(seed + i * 7u + (i >> 3));
}

static void testSpi(void)
{
    Sim m;
    QcomGeniSpi s;

    // Protocol / FIFO-interface / geometry refusals, then a clean init.
    spiMake(&m, &s);
    m.fwRev = QCOM_GENI_PROTO_UART << QCOM_GENI_FW_PROTO_SHIFT;
    CHECK(qcom_geni_spi_init(&s) == GENI_ERR_PROTO);
    spiMake(&m, &s);
    m.ifDisable = 1;
    CHECK(qcom_geni_spi_init(&s) == GENI_ERR_NOTSUP);
    spiMake(&m, &s);
    m.ifDisable = 1;
    s.allowFifoDisabled = 1;
    CHECK(qcom_geni_spi_init(&s) == 0 && s.info.fifoDisabled);
    spiMake(&m, &s);
    m.hwParam0 = (16u << 24) | (16u << 16);
    CHECK(qcom_geni_spi_init(&s) == GENI_ERR_NODEV);
    spiMake(&m, &s);
    CHECK(qcom_geni_spi_init(&s) == 0);
    CHECK(s.info.txFifoDepth == FIFO_DEPTH && s.info.fifoWidthBits == 32u && s.oversampling == 1u);
    CHECK(m.reg[SE_GENI_RX_WATERMARK_REG / 4] == FIFO_DEPTH - 3u);
    CHECK(m.reg[SE_GENI_RX_RFR_WATERMARK_REG / 4] == FIFO_DEPTH - 2u);
    CHECK(m.reg[SE_GENI_DMA_MODE_EN / 4] == 0u);
    CHECK((m.reg[SE_GENI_CGC_CTRL / 4] & 0x7fu) == 0x7fu);
    CHECK((m.reg[SE_IRQ_EN / 4] & (QCOM_GENI_IRQ_M_EN | QCOM_GENI_IRQ_S_EN)) ==
          (QCOM_GENI_IRQ_M_EN | QCOM_GENI_IRQ_S_EN));
    // FIFO mode: the four polled sources, slave done, DMA mode off, no manual chip select.
    CHECK((m.reg[SE_GENI_M_IRQ_EN / 4] & QCOM_GENI_M_FIFO_IRQ_EN) == QCOM_GENI_M_FIFO_IRQ_EN);
    CHECK((m.reg[SE_GENI_S_IRQ_EN / 4] & QCOM_GENI_S_CMD_DONE_EN) != 0u);
    CHECK((m.reg[SE_SPI_TRANS_CFG / 4] & QCOM_GENI_SPI_CS_TOGGLE) == 0u);
    CHECK(m.reg[SE_SPI_LOOPBACK / 4] == 0u && m.reg[SE_SPI_DEMUX_SEL / 4] == 0u);
    spiMake(&m, &s);
    s.pollOnly = 1;
    CHECK(qcom_geni_spi_init(&s) == 0 && m.reg[SE_IRQ_EN / 4] == 0u);
    // An older QUP: 6-bit depth field; only QUP v1.0 oversamples by two.
    spiMake(&m, &s);
    m.wrapVer = 0x10000000u;
    m.hwParam0 = (32u << 24) | (0x3fu << 16);
    CHECK(qcom_geni_spi_init(&s) == 0);
    CHECK(s.info.txFifoDepth == 0x3fu && s.oversampling == 2u);
    spiMake(&m, &s);
    m.wrapVer = 0x400a0000u;                       // v4.10: 8-bit field
    m.hwParam0 = (32u << 24) | (0x7fu << 16);
    CHECK(qcom_geni_spi_init(&s) == 0 && s.info.txFifoDepth == 0x7fu);

    // Clock divider and its guards.
    spiMake(&m, &s);
    CHECK(qcom_geni_spi_init(&s) == 0);
    CHECK(qcom_geni_spi_set_clock(&s, 19200000u, 100000000u, 0u) == 0);
    CHECK(m.reg[SE_GENI_SER_M_CLK_CFG / 4] == ((6u << QCOM_GENI_CLK_DIV_SHIFT) | QCOM_GENI_SER_CLK_EN));
    CHECK(m.reg[SE_GENI_CLK_SEL / 4] == 0u);
    CHECK(qcom_geni_spi_set_clock(&s, 0u, 100000000u, 0u) == GENI_ERR_PARAM);
    CHECK(qcom_geni_spi_set_clock(&s, 1000000u, 100000000u, 8u) == GENI_ERR_PARAM);
    CHECK(qcom_geni_spi_set_clock(&s, 1u, 0u, 0u) == GENI_ERR_PARAM);
    CHECK(qcom_geni_spi_set_clock(&s, 19200000u, 100000000u, 0u) == 0);

    // Mode 0 -> mode 3 with chip select 1, then back.
    CHECK(qcom_geni_spi_setup(&s, 0u, 0u) == 0);
    CHECK(m.reg[SE_SPI_CPHA / 4] == 0u && m.reg[SE_SPI_CPOL / 4] == 0u);
    CHECK(qcom_geni_spi_setup(&s, QCOM_GENI_SPI_CPHA | QCOM_GENI_SPI_CPOL | QCOM_GENI_SPI_CS_HIGH, 1u) == 0);
    CHECK(m.reg[SE_SPI_CPHA / 4] == QCOM_GENI_SPI_CPHA_BIT);
    CHECK(m.reg[SE_SPI_CPOL / 4] == QCOM_GENI_SPI_CPOL_BIT);
    CHECK(m.reg[SE_SPI_DEMUX_SEL / 4] == 1u);
    CHECK(m.reg[SE_SPI_DEMUX_OUTPUT_INV / 4] == 2u);
    CHECK(qcom_geni_spi_setup(&s, 0u, 0u) == 0);
    CHECK(m.reg[SE_SPI_CPHA / 4] == 0u && m.reg[SE_SPI_CPOL / 4] == 0u);
    CHECK(m.reg[SE_SPI_DEMUX_OUTPUT_INV / 4] == 0u);
    CHECK(qcom_geni_spi_setup(&s, 0u, 16u) == GENI_ERR_PARAM);
    CHECK(qcom_geni_spi_setup(&s, QCOM_GENI_SPI_LOOP, 0u) == 0);
    CHECK(m.reg[SE_SPI_LOOPBACK / 4] == QCOM_GENI_SPI_LOOPBACK_ENABLE);
    CHECK(qcom_geni_spi_setup(&s, 0u, 0u) == 0 && m.reg[SE_SPI_LOOPBACK / 4] == 0u);

    // PIO full duplex over a spread of lengths, including non-multiples of the FIFO word.
    static UINT8 tx[8192], rx[8192];
    const UINTN lens[] = {1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 60, 63, 64, 65, 67, 68, 100, 256, 1000, 5425};
    for (UINTN li = 0; li < sizeof lens / sizeof *lens; ++li) {
        const UINTN n = lens[li];
        fillBytes(tx, n, (unsigned)li);
        memset(rx, 0, sizeof rx);
        const INT32 r = qcom_geni_spi_transfer(&s, tx, rx, n, 0);
        if (r) {
            printf("  (full duplex len %u -> %d)\n", (unsigned)n, r);
            fail("PIO full-duplex transfer failed", __LINE__);
        }
        ++gChecks;
        CHECK((m.lastCmd0 >> QCOM_GENI_M_OPCODE_SHIFT) == QCOM_GENI_M_CMD_TX_RX);
        CHECK((m.lastCmd0 & QCOM_GENI_M_PARAMS_MASK) == 0u);
        if (!(m.seenN == n && memcmp(m.seenTx, tx, n) == 0)) {
            printf("  (PIO len %u: the engine saw %u bytes)\n", (unsigned)n,
                   (unsigned)m.seenN);
            fail("PIO TX byte mismatch", __LINE__);
        }
        CHECK(m.seenN == n && memcmp(m.seenTx, tx, n) == 0);
        for (UINTN i = 0; i < n; ++i) {
            if (rx[i] != slaveByte(tx[i], (UINT32)i)) fail("PIO rx byte mismatch", __LINE__);
        }
        CHECK(m.maxTxn <= FIFO_DEPTH);
        CHECK(m.reg[SE_GENI_TX_TRANS_LEN / 4] == n && m.reg[SE_GENI_RX_TRANS_LEN / 4] == n);
    }
    // keepCs sets the fragmentation parameter.
    fillBytes(tx, 4, 9);
    CHECK(qcom_geni_spi_transfer(&s, tx, rx, 4u, 1) == 0);
    CHECK((m.lastCmd0 & QCOM_GENI_M_PARAM_FRAGMENTATION) != 0u);
    // TX only, RX only.
    fillBytes(tx, 129, 3);
    CHECK(qcom_geni_spi_transfer(&s, tx, NULL, 129u, 0) == 0);
    CHECK((m.lastCmd0 >> QCOM_GENI_M_OPCODE_SHIFT) == QCOM_GENI_M_CMD_TX_ONLY);
    CHECK(m.seenN == 129u && memcmp(m.seenTx, tx, 129) == 0);
    memset(rx, 0, 70);
    CHECK(qcom_geni_spi_transfer(&s, NULL, rx, 70u, 0) == 0);
    CHECK((m.lastCmd0 >> QCOM_GENI_M_OPCODE_SHIFT) == QCOM_GENI_M_CMD_RX_ONLY);
    for (UINTN i = 0; i < 70u; ++i) CHECK(rx[i] == slaveByte(0, (UINT32)i));
    // Packing registers for 8-bit words, MSB first, four per FIFO word.
    CHECK(m.reg[SE_GENI_TX_PACKING_CFG0 / 4] == 0x7f8feu);
    CHECK(m.reg[SE_GENI_TX_PACKING_CFG1 / 4] == 0xffefeu);
    CHECK(m.reg[SE_GENI_RX_PACKING_CFG0 / 4] == 0x7f8feu);
    CHECK(m.reg[SE_GENI_RX_PACKING_CFG1 / 4] == 0xffefeu);
    CHECK(m.reg[SE_SPI_WORD_LEN / 4] == QCOM_GENI_SPI_WORD_LEN_MIN);
    CHECK(m.reg[SE_GENI_BYTE_GRAN / 4] == 0u);
    // Argument errors.
    CHECK(qcom_geni_spi_transfer(&s, tx, rx, 0u, 0) == GENI_ERR_PARAM);
    CHECK(qcom_geni_spi_transfer(&s, NULL, NULL, 4u, 0) == GENI_ERR_PARAM);
    CHECK(qcom_geni_spi_transfer(NULL, tx, rx, 4u, 0) == GENI_ERR_PARAM);

    // A FIFO-interface error bit ends the transfer as an I/O failure.
    m.injectError = 1;
    CHECK(qcom_geni_spi_transfer(&s, tx, rx, 8u, 0) == GENI_ERR_IO);
    m.injectError = 0;
    CHECK(qcom_geni_spi_transfer(&s, tx, rx, 8u, 0) == 0);

    // Underrun: the FIFO words never reach the slave, so the command never completes. The core
    // must stop at pollLimit, snapshot the engine, cancel, abort, and report a timeout.
    m.starve = 4;
    m.writesCancel = m.writesAbort = 0;
    s.snapValid = 0;
    CHECK(qcom_geni_spi_transfer(&s, tx, rx, 32u, 0) == GENI_ERR_TIMEOUT);
    CHECK(s.snapValid == 1);
    // This engine still answers the cancel, so the recovery stops there instead of aborting.
    CHECK(m.writesCancel == 1u && m.writesAbort == 0u);
    m.starve = 0;
    m.irq = 0;
    CHECK(qcom_geni_spi_transfer(&s, tx, rx, 12u, 0) == 0);

    // A completely stuck engine: same recovery, and the snapshot captured the live status.
    m.stuck = 1;
    m.writesCancel = m.writesAbort = 0;
    s.snapValid = 0;
    CHECK(qcom_geni_spi_transfer(&s, tx, rx, 8u, 0) == GENI_ERR_TIMEOUT);
    CHECK(s.snapValid == 1 && m.writesCancel == 1u && m.writesAbort == 1u);
    m.stuck = 0;
    m.irq = 0;
    fillBytes(tx, 12, 1);
    CHECK(qcom_geni_spi_transfer(&s, tx, rx, 12u, 0) == 0);

    // SE DMA mode: buffers, cache callbacks, every direction, errors, timeout and the canary.
    {
        static UINT8 dtx[4096], drx[4096];
        spiMake(&m, &s);
        m.ifDisable = 1;
        CHECK(qcom_geni_spi_init(&s) == GENI_ERR_NOTSUP);
        spiMake(&m, &s);
        m.ifDisable = 1;
        s.useDma = 1;
        CHECK(qcom_geni_spi_init(&s) == GENI_ERR_PARAM);   // buffers are required
        spiMake(&m, &s);
        m.ifDisable = 1;
        s.useDma = 1;
        s.dma = (QcomGeniSpiDma){nullptr, cacheClean, cacheCleanInval, cacheInval, dtx, drx,
                                 (UINT64)(uintptr_t)dtx, (UINT64)(uintptr_t)drx, sizeof dtx};
        CHECK(qcom_geni_spi_init(&s) == 0);
        CHECK(m.reg[SE_GENI_DMA_MODE_EN / 4] == QCOM_GENI_DMA_MODE_EN);
        CHECK((m.reg[SE_GENI_M_IRQ_EN / 4] &
               (QCOM_GENI_M_CMD_DONE_EN | QCOM_GENI_M_TX_FIFO_WATERMARK_EN |
                QCOM_GENI_M_RX_FIFO_WATERMARK_EN | QCOM_GENI_M_RX_FIFO_LAST_EN)) == 0u);
        CHECK(qcom_geni_spi_set_clock(&s, 19200000u, 100000000u, 0u) == 0);
        CHECK(qcom_geni_spi_setup(&s, QCOM_GENI_SPI_CPHA | QCOM_GENI_SPI_CPOL, 0u) == 0);
        const UINTN dl[] = {1, 3, 4, 5, 63, 64, 100, 1000, 4096};
        for (UINTN li = 0; li < sizeof dl / sizeof *dl; ++li) {
            const UINTN n = dl[li];
            fillBytes(tx, n, (unsigned)li + 40u);
            memset(rx, 0, sizeof rx);
            const INT32 r = qcom_geni_spi_transfer(&s, tx, rx, n, (INT32)(li & 1u));
            if (r) {
                printf("  (dma full duplex len %u -> %d)\n", (unsigned)n, r);
                fail("DMA full-duplex transfer failed", __LINE__);
            }
            ++gChecks;
            CHECK((m.lastCmd0 >> QCOM_GENI_M_OPCODE_SHIFT) == QCOM_GENI_M_CMD_TX_RX);
            CHECK(((m.lastCmd0 & QCOM_GENI_M_PARAM_FRAGMENTATION) != 0u) == ((li & 1u) != 0u));
            CHECK(m.seenN == n && memcmp(m.seenTx, tx, n) == 0);
            for (UINTN i = 0; i < n; ++i) {
                if (rx[i] != slaveByte(tx[i], (UINT32)i)) fail("DMA rx byte mismatch", __LINE__);
            }
            CHECK(m.dmaTxStat == 0u && m.dmaRxStat == 0u);
        }
        CHECK(gCache.clean == sizeof dl / sizeof *dl);
        CHECK(gCache.cleanInval == gCache.clean && gCache.inval == gCache.clean);
        CHECK(s.lastTxIn == 4096u && s.lastRxIn == 4096u);
        // TX only, RX only, and the buffer-size guard.
        fillBytes(tx, 33, 5);
        CHECK(qcom_geni_spi_transfer(&s, tx, NULL, 33u, 0) == 0);
        CHECK((m.lastCmd0 >> QCOM_GENI_M_OPCODE_SHIFT) == QCOM_GENI_M_CMD_TX_ONLY);
        CHECK(memcmp(m.seenTx, tx, 33) == 0);
        memset(rx, 0, 20);
        CHECK(qcom_geni_spi_transfer(&s, NULL, rx, 20u, 0) == 0);
        CHECK((m.lastCmd0 >> QCOM_GENI_M_OPCODE_SHIFT) == QCOM_GENI_M_CMD_RX_ONLY);
        for (UINTN i = 0; i < 20u; ++i) CHECK(rx[i] == slaveByte(0, (UINT32)i));
        CHECK(qcom_geni_spi_transfer(&s, tx, rx, sizeof dtx + 1u, 0) == GENI_ERR_PARAM);

        // The canary: bytes the engine never wrote are recognisable in the caller's buffer, so a
        // short DMA transfer cannot pass for a full one.
        m.dmaShort = 1;
        memset(rx, 0, 16);
        fillBytes(tx, 16, 7);
        CHECK(qcom_geni_spi_transfer(&s, tx, rx, 16u, 0) == 0);
        CHECK(rx[15] == 0x5au && drx[15] == 0x5au);
        for (UINTN i = 0; i < 15u; ++i) CHECK(rx[i] == slaveByte(tx[i], (UINT32)i));
        m.dmaShort = 0;
        // A DMA bus error, then a stuck engine: cancel/abort plus both FSM resets.
        m.injectError = 1;
        CHECK(qcom_geni_spi_transfer(&s, tx, rx, 8u, 0) == GENI_ERR_IO);
        m.injectError = 0;
        m.dmaTxStat = m.dmaRxStat = 0;
        m.stuck = 1;
        m.writesCancel = m.writesAbort = 0;
        m.fsmRst = 0;
        s.snapValid = 0;
        CHECK(qcom_geni_spi_transfer(&s, tx, rx, 8u, 0) == GENI_ERR_TIMEOUT);
        CHECK(s.snapValid == 1);
        CHECK(m.writesCancel == 1u && m.writesAbort == 1u && m.fsmRst == 2u);
        m.stuck = 0;
        m.irq = 0;
        m.dmaTxStat = m.dmaRxStat = 0;
        fillBytes(tx, 12, 1);
        CHECK(qcom_geni_spi_transfer(&s, tx, rx, 12u, 0) == 0);
    }
}

int main(void)
{
    testSeCore();
    testI2cStateMachine();
    testI2cBus();
    testSpi();
    printf("PASS: GENI SE core, I2C state machine, I2C bus (3 device shapes) and SPI PIO/DMA "
           "against the register model (%u checks)\n", gChecks);
    return 0;
}

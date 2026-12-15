/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The protocol-independent GENI serial-engine operations of QcomGeniSe.h.
 *
 * No logging and no global state: a caller that wants to report what happened reads the values
 * back (or logs around the call). Every register write here is one the board's I2C and SPI
 * drivers already issued inline -- the point of the file is that there is now exactly one copy. */
#include "QcomGeniSe.h"

/* HW_PARAM_0/1 hold the FIFO geometry; the field width depends on the QUP revision, so the
 * mask is the caller's. A field that reads zero means the register is absent on that revision:
 * the engine then has the smallest FIFO these cores ship with. */
UINT32 qcom_geni_se_fifo_depth(UINT32 hwParam, UINT32 mask)
{
    const UINT32 words = (hwParam & mask) >> QCOM_GENI_FIFO_DEPTH_SHIFT;
    return words ? words : QCOM_GENI_FIFO_DEFAULT_DEPTH;
}

UINT32 qcom_geni_se_get_proto(const QcomGeniIo *io)
{
    return qcomGeniSeProtoFromRevision(qcomGeniSeRd(io, SE_GENI_FW_REVISION));
}

UINT32 qcom_geni_se_get_tx_fifo_depth(const QcomGeniIo *io)
{
    return qcom_geni_se_fifo_depth(qcomGeniSeRd(io, SE_GENI_HW_PARAM_0),
                                   (UINT32)QCOM_GENI_FIFO_DEPTH_MASK << QCOM_GENI_FIFO_DEPTH_SHIFT);
}

UINT32 qcom_geni_se_get_tx_fifo_width(const QcomGeniIo *io)
{
    const UINT32 param = qcomGeniSeRd(io, SE_GENI_HW_PARAM_0);
    return (param >> QCOM_GENI_FIFO_WIDTH_SHIFT) & QCOM_GENI_FIFO_WIDTH_MASK;
}

UINT32 qcom_geni_se_get_rx_fifo_depth(const QcomGeniIo *io)
{
    return qcom_geni_se_fifo_depth(qcomGeniSeRd(io, SE_GENI_HW_PARAM_1),
                                   (UINT32)QCOM_GENI_FIFO_DEPTH_MASK << QCOM_GENI_FIFO_DEPTH_SHIFT);
}

/* geni_se_io_init: the QUP defaults plus the caller's interrupt lines. The 0x7f in CGC_CTRL and
 * OUTPUT_CTRL is "every branch clocked on, every output driven", which is what a FIFO-mode
 * transfer needs; FORCE_DEFAULT makes the engine ignore its reset-time strapping. */
VOID qcom_geni_se_io_init(const QcomGeniIo *io, UINT32 irqEn)
{
    qcomGeniSeRmwSet(io, SE_GENI_CGC_CTRL, QCOM_GENI_DEFAULT_CGC_EN);
    qcomGeniSeRmwSet(io, SE_DMA_GENERAL_CFG,
                     QCOM_GENI_AHB_SEC_SLV_CGC_ON | QCOM_GENI_DMA_AHB_SLV_CGC_ON |
                         QCOM_GENI_DMA_TX_CGC_ON | QCOM_GENI_DMA_RX_CGC_ON);
    qcomGeniSeWr(io, SE_GENI_OUTPUT_CTRL, QCOM_GENI_DEFAULT_IO_OUTPUT_CTRL);
    qcomGeniSeWr(io, SE_GENI_FORCE_DEFAULT, QCOM_GENI_FORCE_DEFAULT);
    qcomGeniSeWr(io, SE_GSI_EVENT_EN, 0u);
    if (irqEn) qcomGeniSeRmwSet(io, SE_IRQ_EN, irqEn);
}

VOID qcom_geni_se_irq_clear(const QcomGeniIo *io)
{
    qcomGeniSeWr(io, SE_GSI_EVENT_EN, 0u);
    qcomGeniSeWr(io, SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
    qcomGeniSeWr(io, SE_GENI_S_IRQ_CLEAR, 0xffffffffu);
   /* SE_DMA_{TX,RX}_IRQ_CLR live in the DMA window the SPI core owns; the master and slave
    * latches plus GSI are the engine-wide part every protocol shares. */
}

/* geni_se_select_fifo_mode. The UART's firmware runs its own DMA and would be pushed off the
 * FIFO interface by these enables, so the IRQ bits are protocol-gated while the mode bit is
 * not: a UART that falls back to FIFO still needs the engine out of DMA mode. */
VOID qcom_geni_se_select_fifo(const QcomGeniIo *io, UINT32 proto)
{
    UINT32 val = qcomGeniSeRd(io, SE_GENI_M_IRQ_EN);
    if (proto != QCOM_GENI_PROTO_UART) val |= QCOM_GENI_M_FIFO_IRQ_EN;
    qcomGeniSeWr(io, SE_GENI_M_IRQ_EN, val);

    val = qcomGeniSeRd(io, SE_GENI_S_IRQ_EN);
    if (proto != QCOM_GENI_PROTO_UART) val |= QCOM_GENI_S_CMD_DONE_EN;
    qcomGeniSeWr(io, SE_GENI_S_IRQ_EN, val);

    qcomGeniSeWr(io, SE_GENI_DMA_MODE_EN,
                 qcomGeniSeRd(io, SE_GENI_DMA_MODE_EN) & ~QCOM_GENI_DMA_MODE_EN);
}

/* se_get_packing_config, word for word: iter vectors of at most eight bits each, the source bit
 * index walking down from bpw-1 for MSB-first and up from 0 for LSB-first, one vector per byte
 * of the packed word, the last one carrying the stop bit. The vectors land two per CFG register,
 * and the byte granularity follows the word size. */
VOID qcom_geni_se_config_packing(const QcomGeniIo *io, UINT32 bpw, UINT32 packWords, BOOL msbFirst)
{
    UINT32 cfg[QCOM_GENI_PACK_VECTORS] = {0u, 0u, 0u, 0u};
    const INT32 idxStart = msbFirst ? (INT32)bpw - 1 : 0;
    const INT32 idxDelta = msbFirst ? -8 : 8;
    const UINT32 ceilBpw = (bpw + 7u) & ~7u;
    const UINT32 iter = ceilBpw * packWords / 8u;
    INT32 idx = idxStart, tempBpw = (INT32)bpw;

    if (iter == 0u || iter > QCOM_GENI_PACK_VECTORS) return;
    for (UINT32 i = 0; i < iter; ++i) {
        const UINT32 len = (UINT32)((tempBpw < 8 ? tempBpw : 8) - 1);
        cfg[i] = ((UINT32)idx << QCOM_GENI_PACK_START_SHIFT) |
                 ((UINT32)(msbFirst ? 1 : 0) << QCOM_GENI_PACK_DIR_SHIFT) |
                 (len << QCOM_GENI_PACK_LEN_SHIFT);
        if (tempBpw <= 8) {
            idx = (INT32)(i + 1u) * 8 + idxStart;
            tempBpw = (INT32)bpw;
        } else {
            idx += idxDelta;
            tempBpw -= 8;
        }
    }
    cfg[iter - 1u] |= QCOM_GENI_PACK_STOP;

    const UINT32 cfg0 = cfg[0] | (cfg[1] << QCOM_GENI_PACK_VECTOR_SHIFT);
    const UINT32 cfg1 = cfg[2] | (cfg[3] << QCOM_GENI_PACK_VECTOR_SHIFT);
    qcomGeniSeWr(io, SE_GENI_TX_PACKING_CFG0, cfg0);
    qcomGeniSeWr(io, SE_GENI_TX_PACKING_CFG1, cfg1);
    qcomGeniSeWr(io, SE_GENI_RX_PACKING_CFG0, cfg0);
    qcomGeniSeWr(io, SE_GENI_RX_PACKING_CFG1, cfg1);
    if (packWords || bpw == 32u) qcomGeniSeWr(io, SE_GENI_BYTE_GRAN, bpw / 16u);
}

VOID qcom_geni_se_cancel_m_cmd(const QcomGeniIo *io)
{
    qcomGeniSeWr(io, SE_GENI_M_CMD_CTRL_REG, QCOM_GENI_M_CMD_CANCEL);
}

VOID qcom_geni_se_abort_m_cmd(const QcomGeniIo *io)
{
    qcomGeniSeWr(io, SE_GENI_M_CMD_CTRL_REG, QCOM_GENI_M_CMD_ABORT);
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* One register transfer at a time on a Qualcomm GENI serial engine running the I2C firmware, as
 * an event-driven state machine: the owner starts a transfer, then feeds the engine's M_IRQ
 * status (from its interrupt handler or a timer poll) until the transfer is done or failed, and
 * calls the timeout step when its deadline passes. Nothing here waits or spins: every call does
 * a few register accesses and returns.
 *
 * A register write is one 2-byte write {register, value}; a register read is a 1-byte write
 * {register} that holds the stop condition, then a 1-byte read. A transfer that stops answering
 * is cancelled, then aborted, as the engine documents. Buffered transfers move any length
 * through the FIFO: each TX watermark event fills the free FIFO words, each RX watermark or last
 * event empties it.
 *
 * This is the exact state machine of Backlight/GeniI2c.{h,c} (same phases, same status-bit
 * handling, same counters) moved onto the shared QcomGeniSe register window, so the three
 * drivers that used to carry their own copy can share one. No blocking calls were introduced:
 * QcomGeniI2cBus.cpp is the synchronous layer, and it is built on top of this file, not instead
 * of it. */
#ifndef QCOM_GENI_I2C_H
#define QCOM_GENI_I2C_H
#include "types.h"
#include "QcomGeniSe.h"
#ifdef __cplusplus
extern "C" {
#endif

/* What the engine is set to raise its line for. The GP bits [14:9] are the I2C firmware's own
 * faults (NACK, bus error, arbitration lost), so they count as errors too. */
#define QCOM_GENI_I2C_M_GP_IRQ (0x3fu << 9)
#define QCOM_GENI_I2C_M_ERRORS                                                                \
    (QCOM_GENI_M_CMD_OVERRUN_EN | QCOM_GENI_M_ILLEGAL_CMD_EN | QCOM_GENI_M_CMD_FAILURE_EN | \
     QCOM_GENI_I2C_M_GP_IRQ)
#define QCOM_GENI_I2C_M_IRQ_WANTED                                                            \
    (QCOM_GENI_M_CMD_DONE_EN | QCOM_GENI_I2C_M_ERRORS | QCOM_GENI_M_CMD_CANCEL_EN |            \
     QCOM_GENI_M_CMD_ABORT_EN | QCOM_GENI_M_TX_FIFO_WATERMARK_EN)
/* SE_GENI_M_CMD0 opcode [29:27] and the I2C stop-stretch parameter. */
#define QCOM_GENI_I2C_OP_WRITE 1
#define QCOM_GENI_I2C_OP_READ 2
#define QCOM_GENI_I2C_STOP_STRETCH (1u << 2)
#define QCOM_GENI_I2C_ADDRESS_SHIFT 9
/* The command phase of a read holds the stop condition; a write phase closes the transfer. */
#define QCOM_GENI_I2C_MAX_CMD_BYTES 8u
#define QCOM_GENI_I2C_MAX_READ_BYTES 4u

enum {QcomGeniI2cIdle, QcomGeniI2cTxWait, QcomGeniI2cWriteDone, QcomGeniI2cReadDone,
      QcomGeniI2cCancelling, QcomGeniI2cAborting};
enum {QcomGeniI2cPending = 0, QcomGeniI2cDone = 1, QcomGeniI2cFailed = 2};
/* Why the last transfer failed. */
enum {QcomGeniI2cOk = 0, QcomGeniI2cErrBusy, QcomGeniI2cErrBus, QcomGeniI2cErrTimeout,
      QcomGeniI2cErrNoData, QcomGeniI2cErrState};

typedef struct QcomGeniI2c {
    QcomGeniIo io;
    UINT8 address, phase, reading, hold;
    UINT8 reg, value, error, data;
    UINT8 txWords, rxLength;
    UINT32 tx[2], length;
    UINT32 rx;                       /* the bytes read, first byte in bits 7:0 */
    UINT32 errorStatus;              /* the M_IRQ status of the last failure */
    UINT32 done, failed, timeouts, stray;
    /* Buffered transfers: the owner's buffers (its own until the transfer ends), the bytes moved
     * so far, the FIFO depths in words. */
    const UINT8 *txBuffer;
    UINT8 *rxBuffer;
    UINT32 txDone, rxDone, rxTotal;
    UINT32 txFifoWords, rxFifoWords;
} QcomGeniI2c;

/* Checks that the engine runs the I2C firmware with its clock and timing set (the boot loader's),
 * selects FIFO mode with 8-bit packing and enables the interrupts this core needs. The QUP
 * bring-up defaults are programmed first (qcom_geni_se_io_init), which is the block each of the
 * three call sites used to write inline before preparing. Returns 0, or -1 when the engine is not
 * usable. *config receives proto << 24 | M_CLK_CFG bits 23:0 either way. */
INT32 qcom_geni_i2c_prepare(QcomGeniI2c *g, const QcomGeniIo *io, UINT8 address, UINT32 *config);

INT32 qcom_geni_i2c_start_write(QcomGeniI2c *g, UINT8 reg, UINT8 value);
INT32 qcom_geni_i2c_start_read(QcomGeniI2c *g, UINT8 reg);
/* Multi-byte forms for devices with wider registers: write 1..8 bytes; or write 1..4 bytes
 * (holding the stop condition), then read 1..4 bytes into g->rx. */
INT32 qcom_geni_i2c_start_write_bytes(QcomGeniI2c *g, const UINT8 *bytes, UINT32 length);
INT32 qcom_geni_i2c_start_read_bytes(QcomGeniI2c *g, const UINT8 *bytes, UINT32 length,
                                     UINT32 readLength);
/* Buffered forms of any length: write length bytes from bytes; or write commandLength (1..8)
 * bytes holding the stop condition, then read length bytes into buffer. RX watermark and last
 * interrupts are enabled for the read only. */
INT32 qcom_geni_i2c_start_write_buffer(QcomGeniI2c *g, const UINT8 *bytes, UINT32 length);
INT32 qcom_geni_i2c_start_read_buffer(QcomGeniI2c *g, const UINT8 *command, UINT32 commandLength,
                                      UINT8 *buffer, UINT32 length);

/* Feeds M_IRQ status bits (already cleared by whoever read them). Returns QcomGeniI2cPending,
 * QcomGeniI2cDone (the read value in g->data) or QcomGeniI2cFailed. */
INT32 qcom_geni_i2c_event(QcomGeniI2c *g, UINT32 status);
/* Reads and clears the status itself, then as qcom_geni_i2c_event (for a timer poll; the
 * interrupt handler does the same in its context). */
INT32 qcom_geni_i2c_poll(QcomGeniI2c *g);
/* The owner's deadline for the current step passed: a pending transfer is cancelled, a cancel
 * that is not acknowledged is aborted and an abort that is not acknowledged ends the transfer
 * anyway. Returns as qcom_geni_i2c_event. */
INT32 qcom_geni_i2c_timeout(QcomGeniI2c *g);

static inline INT32 qcom_geni_i2c_busy(const QcomGeniI2c *g)
{
    return g->phase != QcomGeniI2cIdle;
}

/* The first read byte g->rx carries (a 16-bit little-endian word's low half). */
static inline UINT16 qcomGeniI2cRx16(const QcomGeniI2c *g)
{
    return (UINT16)(g->rx & 0xffffu);
}

#ifdef __cplusplus
}
#endif
#endif /* QCOM_GENI_I2C_H */

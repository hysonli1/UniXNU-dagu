/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* One register transfer at a time on a Qualcomm GENI serial engine running the I2C firmware, as an event-driven state machine: the owner
 * starts a transfer, then feeds the engine's M_IRQ status (from its interrupt handler or a timer poll) until the transfer is done or
 * failed, and calls the timeout step when its deadline passes. Nothing here waits or spins: every call does a few register accesses and
 * returns. A register write is one 2-byte write {register, value}; a register read is a 1-byte write {register} that holds the stop
 * condition, then a 1-byte read. A transfer that stops answering is cancelled, then aborted, as the engine documents. Buffered transfers
 * move any length through the FIFO: each TX watermark event fills the free FIFO words, each RX watermark or last event empties it. */
#ifndef GENI_I2C_H
#define GENI_I2C_H
#include "types.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Serial engine registers (offsets in the engine's 16 KiB window). */
#define GENI_FW_REVISION 0x68u
#define GENI_IF_DISABLE 0x64u
#define GENI_CLK_CFG 0x48u
#define GENI_BYTE_GRAN 0x254u
#define GENI_DMA_MODE 0x258u
#define GENI_TX_PACK0 0x260u
#define GENI_TX_PACK1 0x264u
#define GENI_TX_LEN 0x26cu
#define GENI_RX_LEN 0x270u
#define GENI_SCL_COUNTERS 0x278u
#define GENI_RX_PACK0 0x284u
#define GENI_RX_PACK1 0x288u
#define GENI_M_CMD0 0x600u
#define GENI_M_CMD_CTRL 0x604u
#define GENI_M_IRQ_STATUS 0x610u
#define GENI_M_IRQ_EN 0x614u
#define GENI_M_IRQ_CLEAR 0x618u
#define GENI_TX_FIFO 0x700u
#define GENI_RX_FIFO 0x780u
#define GENI_TX_FIFO_STATUS 0x800u
#define GENI_RX_FIFO_STATUS 0x804u
#define GENI_TX_WATERMARK 0x80cu
#define GENI_RX_WATERMARK 0x810u
#define GENI_RX_RFR_WATERMARK 0x814u
#define GENI_SE_IRQ_EN 0xe1cu
#define GENI_HW_PARAM_0 0xe24u          /* bits 21:16 TX FIFO depth in words */
#define GENI_HW_PARAM_1 0xe28u          /* bits 21:16 RX FIFO depth in words */
#define GENI_TX_FIFO_WORDS(status) ((status) & 0x0fffffffu)
#define GENI_RX_FIFO_WORDS(status) ((status) & 0x01ffffffu)

/* M_IRQ bits. */
#define GENI_M_CMD_DONE (1u << 0)
#define GENI_M_CMD_OVERRUN (1u << 1)
#define GENI_M_ILLEGAL_CMD (1u << 2)
#define GENI_M_CMD_FAILURE (1u << 3)
#define GENI_M_CMD_CANCEL (1u << 4)
#define GENI_M_CMD_ABORT (1u << 5)
#define GENI_M_GP_IRQ (0x3fu << 9)      /* I2C: NACK, bus error, arbitration lost and the like */
#define GENI_M_RX_WATERMARK (1u << 26)
#define GENI_M_RX_LAST (1u << 27)
#define GENI_M_TX_WATERMARK (1u << 30)
#define GENI_M_ERRORS (GENI_M_CMD_OVERRUN | GENI_M_ILLEGAL_CMD | GENI_M_CMD_FAILURE | GENI_M_GP_IRQ)
/* What the engine is set to raise its line for. */
#define GENI_M_IRQ_WANTED (GENI_M_CMD_DONE | GENI_M_ERRORS | GENI_M_CMD_CANCEL | GENI_M_CMD_ABORT | GENI_M_TX_WATERMARK)
#define GENI_SE_M_IRQ_EN (1u << 2)
#define GENI_CMD_CTRL_ABORT (1u << 1)
#define GENI_CMD_CTRL_CANCEL (1u << 2)
#define GENI_PROTO_I2C 3u
#define GENI_OP_WRITE 1u
#define GENI_OP_READ 2u
#define GENI_STOP_STRETCH (1u << 2)

typedef struct {
    UINT32 (*read)(void *ctx, UINT32 reg);
    void (*write)(void *ctx, UINT32 reg, UINT32 value);
    void *ctx;
} GeniIo;

enum {GeniIdle, GeniTxWait, GeniWriteDone, GeniReadDone, GeniCancelling, GeniAborting};
enum {GeniPending = 0, GeniDone = 1, GeniFailed = 2};
/* Why the last transfer failed. */
enum {GeniOk = 0, GeniErrBusy = 1, GeniErrBus = 2, GeniErrTimeout = 3, GeniErrNoData = 4, GeniErrState = 5};

typedef struct {
    GeniIo io;
    UINT8 address, phase, reading, hold;
    UINT8 reg, value, error, data;
    UINT8 tx_words, rx_length;
    UINT32 tx[2], length;
    UINT32 rx;                       /* the bytes read, first byte in bits 7:0 */
    UINT32 error_status;             /* the M_IRQ status of the last failure */
    UINT32 done, failed, timeouts, stray;
    /* Buffered transfers: the owner's buffers (its own until the transfer ends), the bytes moved so far, the FIFO depths in words. */
    const UINT8 *tx_buffer;
    UINT8 *rx_buffer;
    UINT32 tx_done, rx_done, rx_total;
    UINT32 tx_fifo_words, rx_fifo_words;
} GeniI2c;

/* Checks the engine runs the I2C firmware with its clock and timing set (the boot loader's), selects FIFO mode with 8-bit packing and
 * enables the interrupts this core needs. Returns 0, or -1 when the engine is not usable. *config: proto << 24 | M_CLK_CFG bits 23:0. */
INT32 geni_i2c_prepare(GeniI2c *g, const GeniIo *io, UINT8 address, UINT32 *config);
INT32 geni_i2c_start_write(GeniI2c *g, UINT8 reg, UINT8 value);
INT32 geni_i2c_start_read(GeniI2c *g, UINT8 reg);
/* Multi-byte forms for devices with wider registers: write 1..8 bytes; or write 1..4 bytes (holding the stop condition), then read 1..4
 * bytes into g->rx. */
INT32 geni_i2c_start_write_bytes(GeniI2c *g, const UINT8 *bytes, UINT32 length);
INT32 geni_i2c_start_read_bytes(GeniI2c *g, const UINT8 *bytes, UINT32 length, UINT32 read_length);
/* Buffered forms of any length: write length bytes from bytes; or write command_length (1..8) bytes holding the stop condition, then
 * read length bytes into buffer. RX watermark and last interrupts are enabled for the read only. */
INT32 geni_i2c_start_write_buffer(GeniI2c *g, const UINT8 *bytes, UINT32 length);
INT32 geni_i2c_start_read_buffer(GeniI2c *g, const UINT8 *command, UINT32 command_length, UINT8 *buffer, UINT32 length);
/* Feeds M_IRQ status bits (already cleared by whoever read them). Returns GeniPending, GeniDone (read value in g->data) or GeniFailed. */
INT32 geni_i2c_event(GeniI2c *g, UINT32 status);
/* Reads and clears the status itself, then as geni_i2c_event (for a timer poll; the interrupt handler does the same in its context). */
INT32 geni_i2c_poll(GeniI2c *g);
/* The owner's deadline for the current step passed: a pending transfer is cancelled, a cancel that is not acknowledged is aborted and an
 * abort that is not acknowledged ends the transfer anyway. Returns as geni_i2c_event. */
INT32 geni_i2c_timeout(GeniI2c *g);
static inline INT32 geni_i2c_busy(const GeniI2c *g) {return g->phase != GeniIdle;}

#ifdef __cplusplus
}
#endif
#endif

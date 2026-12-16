/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* One Qualcomm GENI serial engine, the half every protocol driver shares: the register window,
 * the protocol/FIFO identification words, the QUP bring-up defaults, FIFO-mode selection, the
 * packing vectors and the master-command cancel/abort doorbells.
 *
 * The boundary mirrors Linux drivers/platform/msm/qcom-geni-se.c (geni_se_read_proto,
 * geni_se_get_tx_fifo_depth, geni_se_get_tx_fifo_width, geni_se_get_rx_fifo_depth,
 * geni_se_io_init, geni_se_select_fifo_mode, geni_se_cancel_m_cmd, geni_se_abort_m_cmd and
 * se_get_packing_config), with the register values this board's I2C and SPI drivers already use
 * (Backlight/GeniI2c.h, Touch/GeniSpi.h). No code is copied from either.
 *
 * Pure C11, no IOKit, no global state: the engine is reached through two injected callbacks, so
 * a kernel driver passes its uncached window and a host test passes a fake register file. Every
 * macro here is spelled exactly like the legacy per-driver copies so a translation unit that
 * still includes one of them (Wave 1 leaves the consumers untouched) sees an identical
 * replacement list -- a benign redefinition, not a conflicting one.
 *
 * Include path: -I package/core/Common (types.h) plus this directory. */
#ifndef QCOM_GENI_SE_H
#define QCOM_GENI_SE_H
#include "types.h"
#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================================
 * 1. The register window (byte offsets from the SE base; the window is 16 KiB).
 * ============================================================================================ */
#define SE_GENI_FORCE_DEFAULT 0x20
#define SE_GENI_OUTPUT_CTRL 0x24
#define SE_GENI_CGC_CTRL 0x28
#define SE_GENI_STATUS 0x40
#define SE_GENI_SER_M_CLK_CFG 0x48
#define SE_GENI_IF_DISABLE 0x64
#define SE_GENI_FW_REVISION 0x68
#define SE_GENI_CLK_SEL 0x7c
#define SE_GENI_BYTE_GRAN 0x254
#define SE_GENI_DMA_MODE_EN 0x258
#define SE_GENI_TX_PACKING_CFG0 0x260
#define SE_GENI_TX_PACKING_CFG1 0x264
#define SE_GENI_TX_TRANS_LEN 0x26c
#define SE_GENI_RX_TRANS_LEN 0x270
#define SE_I2C_SCL_COUNTERS 0x278
#define SE_GENI_RX_PACKING_CFG0 0x284
#define SE_GENI_RX_PACKING_CFG1 0x288
#define SE_GENI_M_CMD0 0x600
#define SE_GENI_M_CMD_CTRL_REG 0x604
#define SE_GENI_M_IRQ_STATUS 0x610
#define SE_GENI_M_IRQ_EN 0x614
#define SE_GENI_M_IRQ_CLEAR 0x618
#define SE_GENI_S_CMD0 0x640
#define SE_GENI_S_IRQ_EN 0x644
#define SE_GENI_S_IRQ_CLEAR 0x648
#define SE_GENI_TX_FIFOn 0x700
#define SE_GENI_TX_FIFO 0x700
#define SE_GENI_RX_FIFOn 0x780
#define SE_GENI_RX_FIFO 0x780
#define SE_GENI_TX_FIFO_STATUS 0x800
#define SE_GENI_RX_FIFO_STATUS 0x804
#define SE_GENI_TX_WATERMARK_REG 0x80c
#define SE_GENI_RX_WATERMARK_REG 0x810
#define SE_GENI_RX_RFR_WATERMARK_REG 0x814
#define SE_GSI_EVENT_EN 0xe18
#define SE_IRQ_EN 0xe1c
#define SE_HW_PARAM_0 0xe24
#define SE_GENI_HW_PARAM_0 0xe24
#define SE_GENI_HW_PARAM_1 0xe28
#define SE_DMA_GENERAL_CFG 0xe30
/* The shared FW_REVISION name the I2C core and the BT UART driver read; same offset. */
#define QCOM_GENI_SE_FW_REVISION SE_GENI_FW_REVISION
#define QCOM_GENI_SE_IF_DISABLE SE_GENI_IF_DISABLE
#define QCOM_GENI_SE_SCL_COUNTERS SE_I2C_SCL_COUNTERS

/* FW_REVISION[15:8] carries the protocol the engine's firmware implements. */
#define QCOM_GENI_FW_PROTO_SHIFT 8
#define QCOM_GENI_PROTO_NONE 0
#define QCOM_GENI_PROTO_SPI 1
#define QCOM_GENI_PROTO_UART 2
#define QCOM_GENI_PROTO_I2C 3
#define QCOM_GENI_PROTO_INVALID 255

/* HW_PARAM_0/1: [22:16] (or [21:16] on the older QUP revisions) FIFO depth in words,
 * [29:24] FIFO bus width in bits. */
#define QCOM_GENI_FIFO_DEPTH_SHIFT 16
#define QCOM_GENI_FIFO_DEPTH_MASK 0x3f
#define QCOM_GENI_FIFO_DEPTH_WIDE_MASK 0xff
#define QCOM_GENI_FIFO_WIDTH_SHIFT 24
#define QCOM_GENI_FIFO_WIDTH_MASK 0x3f
/* A depth field that reads zero takes the smallest depth these engines have. */
#define QCOM_GENI_FIFO_DEFAULT_DEPTH 16

/* ============================================================================================
 * 2. Bit fields: QUP defaults, IRQ enables, master-command words.
 * ============================================================================================ */
#define QCOM_GENI_FORCE_DEFAULT 1
#define QCOM_GENI_DEFAULT_CGC_EN 0x7f
#define QCOM_GENI_DEFAULT_IO_OUTPUT_CTRL 0x7f
/* SE_DMA_GENERAL_CFG: the four clock gates the QUP defaults leave on. */
#define QCOM_GENI_DMA_RX_CGC_ON (1u << 0)
#define QCOM_GENI_DMA_TX_CGC_ON (1u << 1)
#define QCOM_GENI_DMA_AHB_SLV_CGC_ON (1u << 2)
#define QCOM_GENI_AHB_SEC_SLV_CGC_ON (1u << 3)
/* SE_IRQ_EN: one bit per interrupt line the engine can raise. */
#define QCOM_GENI_IRQ_DMA_RX_EN (1u << 0)
#define QCOM_GENI_IRQ_DMA_TX_EN (1u << 1)
#define QCOM_GENI_IRQ_M_EN (1u << 2)
#define QCOM_GENI_IRQ_S_EN (1u << 3)
#define QCOM_GENI_IRQ_DMA_EN (QCOM_GENI_IRQ_DMA_RX_EN | QCOM_GENI_IRQ_DMA_TX_EN)
/* SE_GENI_DMA_MODE_EN: 1 routes the FIFO interface to the SE DMA master. */
#define QCOM_GENI_DMA_MODE_EN (1u << 0)
/* SE_GENI_M_IRQ_STATUS / _EN / _CLEAR (the same bit positions in all three). */
#define QCOM_GENI_M_CMD_DONE_EN (1u << 0)
#define QCOM_GENI_M_CMD_OVERRUN_EN (1u << 1)
#define QCOM_GENI_M_ILLEGAL_CMD_EN (1u << 2)
#define QCOM_GENI_M_CMD_FAILURE_EN (1u << 3)
#define QCOM_GENI_M_CMD_CANCEL_EN (1u << 4)
#define QCOM_GENI_M_CMD_ABORT_EN (1u << 5)
#define QCOM_GENI_M_RX_FIFO_WATERMARK_EN (1u << 26)
#define QCOM_GENI_M_RX_FIFO_LAST_EN (1u << 27)
#define QCOM_GENI_M_TX_FIFO_WATERMARK_EN (1u << 30)
/* FIFO-interface faults and the IO/data lines the SPI core watches; the I2C core enables the
 * subset its own firmware can raise. */
#define QCOM_GENI_M_IO_DATA_DEASSERT_EN (1u << 22)
#define QCOM_GENI_M_IO_DATA_ASSERT_EN (1u << 23)
#define QCOM_GENI_M_RX_FIFO_RD_ERR_EN (1u << 24)
#define QCOM_GENI_M_RX_FIFO_WR_ERR_EN (1u << 25)
#define QCOM_GENI_M_TX_FIFO_RD_ERR_EN (1u << 28)
#define QCOM_GENI_M_TX_FIFO_WR_ERR_EN (1u << 29)
#define QCOM_GENI_M_FIFO_ERRORS                                                        \
    (QCOM_GENI_M_RX_FIFO_RD_ERR_EN | QCOM_GENI_M_RX_FIFO_WR_ERR_EN |                    \
     QCOM_GENI_M_TX_FIFO_RD_ERR_EN | QCOM_GENI_M_TX_FIFO_WR_ERR_EN)
#define QCOM_GENI_M_ERRORS                                                       \
    (QCOM_GENI_M_CMD_OVERRUN_EN | QCOM_GENI_M_ILLEGAL_CMD_EN | QCOM_GENI_M_CMD_FAILURE_EN)
/* Every source a FIFO-mode SPI core leaves enabled, master and slave side. */
#define QCOM_GENI_M_COMMON_IRQ_EN                                              \
    (0x7eu | QCOM_GENI_M_IO_DATA_DEASSERT_EN | QCOM_GENI_M_IO_DATA_ASSERT_EN | \
     QCOM_GENI_M_FIFO_ERRORS)
#define QCOM_GENI_S_COMMON_IRQ_EN (0x3eu | 0x3e00u | (1u << 24) | (1u << 25))
/* The four sources a FIFO-mode protocol (I2C, SPI) runs on. */
#define QCOM_GENI_M_FIFO_IRQ_EN                                                                    \
    (QCOM_GENI_M_CMD_DONE_EN | QCOM_GENI_M_TX_FIFO_WATERMARK_EN | QCOM_GENI_M_RX_FIFO_WATERMARK_EN | \
     QCOM_GENI_M_RX_FIFO_LAST_EN)
#define QCOM_GENI_S_CMD_DONE_EN (1u << 0)
/* SE_GENI_M_CMD_CTRL_REG doorbells. */
#define QCOM_GENI_M_CMD_CANCEL (1u << 2)
#define QCOM_GENI_M_CMD_ABORT (1u << 1)
/* SE_GENI_M_CMD0: opcode in [29:27], the rest is the protocol's parameter word. */
#define QCOM_GENI_M_OPCODE_SHIFT 27
#define QCOM_GENI_M_PARAMS_MASK 0x7ffffff
#define QCOM_GENI_M_CMD_TX_ONLY 1
#define QCOM_GENI_M_CMD_RX_ONLY 2
#define QCOM_GENI_M_CMD_TX_RX 3
#define QCOM_GENI_M_PARAM_FRAGMENTATION (1u << 2)
/* FIFO status: words currently queued; RX also reports the last partial word. */
#define QCOM_GENI_TX_FIFO_WC_MASK 0x0fffffffu
#define QCOM_GENI_RX_FIFO_WC_MASK 0x01ffffffu
#define QCOM_GENI_RX_FIFO_LAST (1u << 31)
#define QCOM_GENI_RX_FIFO_LAST_VALID_SHIFT 28
#define QCOM_GENI_RX_FIFO_LAST_VALID_MASK 7u
/* Transfer length registers are 24 bits wide. */
#define QCOM_GENI_TRANS_LEN_MASK 0xffffff

/* Packing vectors (se_get_packing_config): each 10-bit vector is
 * {start bit [9:5], direction [4], length-1 [3:1], stop [0]}, four to a CFG register. */
#define QCOM_GENI_PACK_START_SHIFT 5
#define QCOM_GENI_PACK_DIR_SHIFT 4
#define QCOM_GENI_PACK_LEN_SHIFT 1
#define QCOM_GENI_PACK_STOP (1u << 0)
#define QCOM_GENI_PACK_VECTOR_SHIFT 10
#define QCOM_GENI_PACK_VECTORS 4

/* ============================================================================================
 * 3. The injected register access pair
 * ============================================================================================ */
typedef struct QcomGeniIo {
    VOID *ctx;
    UINT32 (*rd)(VOID *ctx, UINT32 offset);
    VOID (*wr)(VOID *ctx, UINT32 offset, UINT32 value);
} QcomGeniIo;

static inline UINT32 qcomGeniSeRd(const QcomGeniIo *io, UINT32 offset)
{
    return io->rd(io->ctx, offset);
}

static inline VOID qcomGeniSeWr(const QcomGeniIo *io, UINT32 offset, UINT32 value)
{
    io->wr(io->ctx, offset, value);
}

static inline VOID qcomGeniSeRmwSet(const QcomGeniIo *io, UINT32 offset, UINT32 bits)
{
    io->wr(io->ctx, offset, io->rd(io->ctx, offset) | bits);
}

/* The protocol word of a FW_REVISION read. Pure, so the host test can feed it directly. */
static inline UINT32 qcomGeniSeProtoFromRevision(UINT32 fwRevision)
{
    return (fwRevision >> QCOM_GENI_FW_PROTO_SHIFT) & 0xffu;
}

/* ============================================================================================
 * 4. The shared operations (QcomGeniSe.c)
 * ============================================================================================ */

/* FW_REVISION[15:8]: QCOM_GENI_PROTO_{NONE,SPI,UART,I2C}. */
UINT32 qcom_geni_se_get_proto(const QcomGeniIo *io);

/* A FIFO depth field decoded out of a HW_PARAM word: (param & mask) >> 16, or
 * QCOM_GENI_FIFO_DEFAULT_DEPTH when the field reads zero. SPI picks its own mask (the QUP
 * revision decides between 0x3f and 0xff), which is why the decoder is public. */
UINT32 qcom_geni_se_fifo_depth(UINT32 hwParam, UINT32 mask);
/* HW_PARAM_0: the TX FIFO depth in words. */
UINT32 qcom_geni_se_get_tx_fifo_depth(const QcomGeniIo *io);
/* HW_PARAM_0[29:24]: the TX FIFO width in bits (0 when the engine reports no width). */
UINT32 qcom_geni_se_get_tx_fifo_width(const QcomGeniIo *io);
/* HW_PARAM_1: the RX FIFO depth in words. */
UINT32 qcom_geni_se_get_rx_fifo_depth(const QcomGeniIo *io);

/* The QUP bring-up defaults every protocol programs once, before its own setup:
 * CGC_CTRL |= 0x7f, DMA_GENERAL_CFG |= 0xf, OUTPUT_CTRL = 0x7f, FORCE_DEFAULT = 1,
 * GSI_EVENT_EN = 0, and SE_IRQ_EN |= irqEn (the caller's line enables; 0 leaves it alone). */
VOID qcom_geni_se_io_init(const QcomGeniIo *io, UINT32 irqEn);

/* Clears every interrupt latch the engine has (master, slave, both DMA channels, GSI). */
VOID qcom_geni_se_irq_clear(const QcomGeniIo *io);

/* Selects the CPU-visible FIFO interface: the FIFO interrupt sources are enabled for every
 * protocol except the UART (which runs on DMA), and SE_GENI_DMA_MODE_EN is cleared. */
VOID qcom_geni_se_select_fifo(const QcomGeniIo *io, UINT32 proto);

/* Programs the TX and RX packing vectors for bpw-bit words packed pack_words per FIFO word,
 * MSB first inside each word when msb_first is set. Equivalent to the sequence GeniSpi.c has
 * always issued (Linux se_get_packing_config + the BYTE_GRAN companion write). */
VOID qcom_geni_se_config_packing(const QcomGeniIo *io, UINT32 bpw, UINT32 packWords, BOOL msbFirst);

/* Doorbells. Both only post the command; the acknowledgement is the matching
 * QCOM_GENI_M_CMD_{CANCEL,ABORT}_EN bit in the next M_IRQ_STATUS read, so a non-blocking
 * owner (the I2C state machine) keeps control and a polling owner (SPI) loops on it. */
VOID qcom_geni_se_cancel_m_cmd(const QcomGeniIo *io);
VOID qcom_geni_se_abort_m_cmd(const QcomGeniIo *io);

/* Did a status word acknowledge the cancel (abort == 0) or the abort (abort != 0)? A command
 * that ran to completion also ends a cancel, so CMD_DONE counts for both. */
static inline BOOL qcomGeniSeCmdAck(UINT32 status, BOOL abort)
{
    const UINT32 bit = abort ? QCOM_GENI_M_CMD_ABORT_EN : QCOM_GENI_M_CMD_CANCEL_EN;
    return ((status & (bit | QCOM_GENI_M_CMD_DONE_EN)) != 0u) ? (BOOL)1 : (BOOL)0;
}

#ifdef __cplusplus
}
#endif
#endif /* QCOM_GENI_SE_H */

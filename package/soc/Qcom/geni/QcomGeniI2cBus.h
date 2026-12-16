/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The synchronous transaction layer every GENI I2C slave driver needs, so that KTZ8866,
 * BQ27Z561 and CS35L41 stop carrying three copies of the same 120 lines:
 *
 *   - one per-SE lock (DaguMmioLock) so two callers cannot interleave command words on the one
 *     engine (the CS35L41 probe used to write geni->address from the outside, which is exactly
 *     the race this closes: the address is now set inside the transaction);
 *   - the 400 kHz fallback (SCL_COUNTERS / M_CLK_CFG) the boot loader sometimes leaves empty,
 *     applied at init, before the engine is prepared;
 *   - the bounded poll: start, feed M_IRQ status until done, and on the deadline (or an engine
 *     error) run quiesce = cancel -> abort -> give up, then return a distinct error code.
 *
 * It sits on top of the non-blocking QcomGeniI2c state machine -- QcomGeniI2c.c stays the one
 * place that knows the transfer phases; this file only decides when to call its steps. Blocking
 * here is explicit and bounded (timeoutUs), which is what a probe-time register read wants.
 *
 * The five convenience forms cover the three device shapes on this board:
 *   8-bit register + 8-bit value            (KTZ8866)
 *   8-bit register + 16-bit little-endian   (BQ27Z561)
 *   4-byte big-endian register + 8-byte raw (CS35L41; encode with the caller's own helper)
 *
 * Include path: -I package/core/Common (types.h), -I package/core/Common/mmio (DaguMmio.h) and this
 * directory. Plain C, extern "C": a `.c` unit and the kernel C++ call the same symbols. */
#ifndef QCOM_GENI_I2C_BUS_H
#define QCOM_GENI_I2C_BUS_H
#include "types.h"
#include "DaguMmio.h"
#include "QcomGeniI2c.h"
#ifdef __cplusplus
extern "C" {
#endif

/* Return codes. Everything is negative so `if (rc)` is the whole error check. */
#define QCOM_I2C_OK 0
#define QCOM_I2C_ERR_PARAM (-1)     /* bad length / NULL buffer */
#define QCOM_I2C_ERR_NOTREADY (-2)  /* init never ran, or it failed */
#define QCOM_I2C_ERR_PROTO (-3)     /* the engine does not run the I2C firmware */
#define QCOM_I2C_ERR_BUSY (-4)      /* the state machine was not idle (another owner mid-step) */
#define QCOM_I2C_ERR_BUS (-5)       /* NACK / bus error / arbitration lost */
#define QCOM_I2C_ERR_TIMEOUT (-6)   /* the deadline passed; the engine was quiesced */
#define QCOM_I2C_ERR_STATE (-7)     /* the engine finished in a phase the core did not expect */
#define QCOM_I2C_ERR_NODATA (-8)    /* the read completed with fewer bytes than asked for */

#define QCOM_I2C_POLL_US 1u
#define QCOM_I2C_TIMEOUT_US_DEFAULT 20000u
/* Capacities: the command phase of a read is at most 8 bytes (the engine's packing window),
 * and a buffered transfer is bounded by the 24-bit length register plus common sense. */
#define QCOM_I2C_MAX_CMD_BYTES 8u
#define QCOM_I2C_MAX_XFER_BYTES 4096u
/* SM8250 400 kHz I2C timing, as i2c-qcom-geni.c programs it: M_CLK_CFG {div=2, enable} and
 * SCL_COUNTERS {high=7, low=10, cycle=24}. The boot loader fills these on a cold boot; a warm
 * one can leave both zero, which is why the fallback exists. */
#define QCOM_I2C_CLK_CFG_400K ((2u << 4) | 1u)
#define QCOM_I2C_SCL_COUNTERS_400K ((7u << 20) | (10u << 10) | 24u)

typedef struct QcomGeniI2cBusConfig {
    UINT8 address;              /* the bus's default slave address */
    UINT32 timeoutUs;           /* per-transaction deadline; 0 = QCOM_I2C_TIMEOUT_US_DEFAULT */
    UINT32 scl400k;             /* SCL_COUNTERS the fallback programs; 0 = the SM8250 value */
    VOID (*udelay)(UINT32 us);  /* poll delay; NULL polls without waiting (host tests) */
} QcomGeniI2cBusConfig;

#define QCOM_I2C_BUS_CONFIG_INIT {0u, 0u, 0u, 0}

typedef struct QcomGeniI2cBus {
    QcomGeniI2c eng;
    DaguMmioLock lock;          /* per-SE: one transaction at a time on this engine */
    UINT32 scl400k;             /* SCL_COUNTERS the 400 kHz fallback programmed (logged) */
    UINT32 timeoutUs;
    VOID (*udelay)(UINT32 us);
    UINT32 protoClock;          /* proto << 24 | M_CLK_CFG, as prepared */
    INT32 ready;
} QcomGeniI2cBus;

/* Maps nothing and touches no IOKit: the caller passes the engine's register pair. Applies the
 * QUP defaults and, when the clock or the SCL timing reads zero, the 400 kHz fallback; then
 * prepares FIFO mode. Returns QCOM_I2C_OK, or QCOM_I2C_ERR_PROTO / ERR_PARAM. */
INT32 qcom_i2c_bus_init(QcomGeniI2cBus *bus, const QcomGeniIo *io,
                        const QcomGeniI2cBusConfig *config);

/* One full transaction under the per-SE lock: `wrBuf` (1..8 bytes for a read, any length for a
 * write) is written from `address`, then `rdLen` bytes are read back into `rdBuf` with a
 * repeated start. rdLen == 0 is a pure write; wrLen == 0 with rdLen > 0 is refused (this core's
 * I2C firmware needs a command phase for a read). On any failure the bus is quiesced before the
 * error code is returned, so the next call starts from idle. */
INT32 qcom_i2c_bus_xfer(QcomGeniI2cBus *bus, UINT8 address, const UINT8 *wrBuf, UINT32 wrLen,
                        UINT8 *rdBuf, UINT32 rdLen);

/* 8-bit register, 8-bit value (KTZ8866). */
INT32 qcom_i2c_write_reg8(QcomGeniI2cBus *bus, UINT8 address, UINT8 reg, UINT8 value);
INT32 qcom_i2c_read_reg8(QcomGeniI2cBus *bus, UINT8 address, UINT8 reg, UINT8 *value);
/* 8-bit register, 16-bit little-endian value (BQ27Z561). */
INT32 qcom_i2c_read_reg16_le(QcomGeniI2cBus *bus, UINT8 address, UINT8 reg, UINT16 *value);
/* Any length write from a caller-built frame (CS35L41's 8-byte big-endian write). */
INT32 qcom_i2c_write_raw(QcomGeniI2cBus *bus, UINT8 address, const UINT8 *bytes, UINT32 length);
/* Write a caller-built command/address phase, then read back (CS35L41's 4-byte big-endian
 * register read, and every other register window wider than a byte). */
INT32 qcom_i2c_write_read(QcomGeniI2cBus *bus, UINT8 address, const UINT8 *command,
                          UINT32 commandLength, UINT8 *buffer, UINT32 length);

/* cancel -> abort -> give up, bounded; returns QCOM_I2C_OK when the engine is idle afterwards.
 * qcom_i2c_bus_xfer already does this on every failure; it is public for a probe that wants to
 * clear an engine inherited in an unknown state. */
INT32 qcom_i2c_bus_quiesce(QcomGeniI2cBus *bus);

static inline INT32 qcomI2cBusReady(const QcomGeniI2cBus *bus)
{
    return bus && bus->ready;
}

#ifdef __cplusplus
}
#endif
#endif /* QCOM_GENI_I2C_BUS_H */

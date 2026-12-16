/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The synchronous GENI I2C transaction layer of QcomGeniI2cBus.h.
 *
 * The poll/quiesce shape is the one DualKtz8866.cpp, DaguFuelGauge.cpp and
 * DaguAudioAmpProbe.cpp each wrote by hand: a 1 us poll until done, the owner's deadline, and a
 * cancel -> abort -> give-up recovery. The differences that mattered between the three copies
 * (a 20 ms step timeout in one, a per-word one in another, no address lock at all in the third)
 * are now the bus's timeoutUs and this file's lock.
 *
 * No IOKit and no file-scope object: the delay is the caller's callback, so the same code runs
 * in the kernel (IODelay) and in the host suite (a counter). */
#include "QcomGeniI2cBus.h"

/* How long one quiesce stage is given before the next (cancel, then abort, then give up). */
#define QCOM_I2C_QUIESCE_US 2000u

namespace {

INT32 errFromEngine(const QcomGeniI2c *g)
{
    switch (g->error) {
    case QcomGeniI2cErrBusy: return QCOM_I2C_ERR_BUSY;
    case QcomGeniI2cErrBus: return QCOM_I2C_ERR_BUS;
    case QcomGeniI2cErrTimeout: return QCOM_I2C_ERR_TIMEOUT;
    case QcomGeniI2cErrNoData: return QCOM_I2C_ERR_NODATA;
    case QcomGeniI2cErrState: return QCOM_I2C_ERR_STATE;
    /* A failed engine always carries one of the codes above; anything else means the state
     * machine reported a failure it could not classify, which is a state error, not success. */
    default: return QCOM_I2C_ERR_STATE;
    }
}

/* cancel -> abort -> give up; the caller holds the bus lock. */
INT32 quiesceLocked(QcomGeniI2cBus *bus)
{
    for (UINTN stage = 0; stage < 3 && qcom_geni_i2c_busy(&bus->eng); ++stage) {
        (void)qcom_geni_i2c_timeout(&bus->eng);
        for (UINT32 us = 0; us < QCOM_I2C_QUIESCE_US && qcom_geni_i2c_busy(&bus->eng); ++us) {
            (void)qcom_geni_i2c_poll(&bus->eng);
            if (bus->udelay) bus->udelay(QCOM_I2C_POLL_US);
        }
    }
    return qcom_geni_i2c_busy(&bus->eng) ? QCOM_I2C_ERR_TIMEOUT : QCOM_I2C_OK;
}

/* Feeds the started transfer until it ends or the deadline passes; the caller holds the bus
 * lock. A failed step is quiesced here, so every return path leaves the engine idle. */
INT32 waitDone(QcomGeniI2cBus *bus)
{
    for (UINT32 us = 0;; us += QCOM_I2C_POLL_US) {
        const INT32 result = qcom_geni_i2c_busy(&bus->eng) ? qcom_geni_i2c_poll(&bus->eng)
                                                          : QcomGeniI2cDone;
        if (result == QcomGeniI2cDone) return QCOM_I2C_OK;
        if (result == QcomGeniI2cFailed) {
            (void)quiesceLocked(bus);
            return errFromEngine(&bus->eng);
        }
        if (us >= bus->timeoutUs) {
            (void)quiesceLocked(bus);
            return QCOM_I2C_ERR_TIMEOUT;
        }
        if (bus->udelay) bus->udelay(QCOM_I2C_POLL_US);
    }
}

}  // namespace

INT32 qcom_i2c_bus_quiesce(QcomGeniI2cBus *bus)
{
    if (!bus || !bus->ready) return QCOM_I2C_ERR_NOTREADY;
    daguMmioLockAcquire(&bus->lock);
    const INT32 rc = quiesceLocked(bus);
    daguMmioLockRelease(&bus->lock);
    return rc;
}

INT32 qcom_i2c_bus_init(QcomGeniI2cBus *bus, const QcomGeniIo *io,
                        const QcomGeniI2cBusConfig *config)
{
    if (!bus || !io || !io->rd || !io->wr || !config) return QCOM_I2C_ERR_PARAM;

    /* Zero by hand: no memset dependency, and the state machine's prepare() wants an all-zero
     * struct before it starts (it zeroes anyway, but the bus fields must not carry garbage). */
    for (UINTN i = 0; i < sizeof *bus; ++i) ((UINT8 *)bus)[i] = 0;
    bus->scl400k = config->scl400k ? config->scl400k : QCOM_I2C_SCL_COUNTERS_400K;
    bus->timeoutUs = config->timeoutUs ? config->timeoutUs : QCOM_I2C_TIMEOUT_US_DEFAULT;
    bus->udelay = config->udelay;
    bus->lock.locked = 0u;   /* DAGU_MMIO_LOCK_INIT, without a compound literal (C++ has none) */

    const UINT32 proto = qcom_geni_se_get_proto(io);
    const UINT32 clock = qcomGeniSeRd(io, SE_GENI_SER_M_CLK_CFG);
    const UINT32 scl = qcomGeniSeRd(io, SE_I2C_SCL_COUNTERS);
    if (proto != QCOM_GENI_PROTO_I2C || (qcomGeniSeRd(io, SE_GENI_IF_DISABLE) & 1u))
        return QCOM_I2C_ERR_PROTO;

    /* A warm-boot engine can come back without its clock gate or its SCL timing: program the
     * QUP defaults and the 400 kHz pair before prepare() rejects the engine for reading zero. */
    if (!(clock & 1u) || !scl) {
        qcom_geni_se_io_init(io, 0u);
        if (!(clock & 1u)) qcomGeniSeWr(io, SE_GENI_SER_M_CLK_CFG, QCOM_I2C_CLK_CFG_400K);
        if (!scl) qcomGeniSeWr(io, SE_I2C_SCL_COUNTERS, bus->scl400k);
    }

    if (qcom_geni_i2c_prepare(&bus->eng, io, config->address, &bus->protoClock) != 0)
        return QCOM_I2C_ERR_PROTO;
    bus->ready = 1;
    return QCOM_I2C_OK;
}

INT32 qcom_i2c_bus_xfer(QcomGeniI2cBus *bus, UINT8 address, const UINT8 *wrBuf, UINT32 wrLen,
                        UINT8 *rdBuf, UINT32 rdLen)
{
    if (!bus || !bus->ready) return QCOM_I2C_ERR_NOTREADY;
    if (!wrBuf || !wrLen || wrLen > QCOM_I2C_MAX_XFER_BYTES) return QCOM_I2C_ERR_PARAM;
    if (rdLen) {
        if (!rdBuf || rdLen > QCOM_I2C_MAX_XFER_BYTES) return QCOM_I2C_ERR_PARAM;
        /* A read is a command phase plus the data the engine clocks back: the command cannot
         * exceed the one FIFO word the firmware packs, and a write phase without a read phase is
         * simply a write. */
        if (wrLen > QCOM_I2C_MAX_CMD_BYTES) return QCOM_I2C_ERR_PARAM;
    }

    INT32 rc;
    daguMmioLockAcquire(&bus->lock);
    /* The slave address belongs to this transaction, not to the engine's owner: setting it under
     * the lock is what stops two drivers from writing one another's address mid-transfer. */
    bus->eng.address = address;
    rc = rdLen ? qcom_geni_i2c_start_read_buffer(&bus->eng, wrBuf, wrLen, rdBuf, rdLen)
               : qcom_geni_i2c_start_write_buffer(&bus->eng, wrBuf, wrLen);
    if (rc == 0) {
        rc = waitDone(bus);
    } else {
        /* Not idle: someone left a step running (or a previous quiesce failed). Clear it. */
        (void)quiesceLocked(bus);
        rc = QCOM_I2C_ERR_BUSY;
    }
    daguMmioLockRelease(&bus->lock);
    return rc;
}

INT32 qcom_i2c_write_reg8(QcomGeniI2cBus *bus, UINT8 address, UINT8 reg, UINT8 value)
{
    const UINT8 frame[2] = {reg, value};
    return qcom_i2c_bus_xfer(bus, address, frame, 2u, NULL, 0u);
}

INT32 qcom_i2c_read_reg8(QcomGeniI2cBus *bus, UINT8 address, UINT8 reg, UINT8 *value)
{
    if (!value) return QCOM_I2C_ERR_PARAM;
    UINT8 data[1] = {0};
    const INT32 rc = qcom_i2c_bus_xfer(bus, address, &reg, 1u, data, 1u);
    if (rc == QCOM_I2C_OK) *value = data[0];
    return rc;
}

INT32 qcom_i2c_read_reg16_le(QcomGeniI2cBus *bus, UINT8 address, UINT8 reg, UINT16 *value)
{
    if (!value) return QCOM_I2C_ERR_PARAM;
    UINT8 data[2] = {0, 0};
    const INT32 rc = qcom_i2c_bus_xfer(bus, address, &reg, 1u, data, 2u);
    if (rc == QCOM_I2C_OK) *value = (UINT16)((UINT16)data[0] | ((UINT16)data[1] << 8));
    return rc;
}

INT32 qcom_i2c_write_raw(QcomGeniI2cBus *bus, UINT8 address, const UINT8 *bytes, UINT32 length)
{
    return qcom_i2c_bus_xfer(bus, address, bytes, length, NULL, 0u);
}

INT32 qcom_i2c_write_read(QcomGeniI2cBus *bus, UINT8 address, const UINT8 *command,
                          UINT32 commandLength, UINT8 *buffer, UINT32 length)
{
    return qcom_i2c_bus_xfer(bus, address, command, commandLength, buffer, length);
}

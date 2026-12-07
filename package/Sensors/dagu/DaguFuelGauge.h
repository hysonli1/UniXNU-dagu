/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu battery fuel gauge: the two TI BQ27Z561 gauges that measure the 1S2P pack, one per
 * half, each on its own QUPv3 GENI I2C engine at SMBus address 0x55:
 *   - master (bit0 of gaugesOnline): wrap1 SE13, DTS qupv3_se13_i2c, i2c@a94000,
 *     SCL/SDA = TLMM GPIO 36/37 on the SOUTH tile, function 1 (qup13);
 *   - slave (bit1 of gaugesOnline): wrap0 SE0, DTS qupv3_se0_i2c, i2c@980000,
 *     SCL/SDA = TLMM GPIO 28/29 on the NORTH tile, function 1 (qup0).
 *
 * This header is the whole contract: DaguFuelGauge.cpp owns the GCC votes, the TLMM mux,
 * the two serial engines and the LOG_*(TAG_SENSOR, SENSOR_FUEL, ...) lines;
 * DaguFuelGaugeCore.h owns the register map and the 1S2P combine. Transfers are polled on
 * GENI's M_IRQ status (no work loop, no interrupts, no DMA), so a poll costs a few hundred
 * microseconds when both gauges answer and is bounded to ~10 ms per register when one does
 * not; it may be called from any kernel context and never blocks for longer than that.
 *
 * The engines are brought up once and kept: dagu_fuel_gauge_init() is idempotent and makes
 * a single attempt (neither the pack nor the two engines is hot-pluggable, so a failed
 * attempt is not retried). Polls after that only move bytes. */
#ifndef DAGU_FUEL_GAUGE_H
#define DAGU_FUEL_GAUGE_H

#include "types.h"
#include "DaguSensorTypes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Votes the two QUP branches back on, muxes the four I2C pins (only where the boot loader
 * left them as GPIO), prepares both engines (SM8250 400 kHz SCL timing when the engine
 * came up without it) and takes one reading to report which gauges answered. Idempotent;
 * true when at least one gauge answered. A false here is not fatal for later calls: the
 * two engines are independent, and one dead gauge still yields a valid pack sample. */
BOOL dagu_fuel_gauge_init(VOID);

/* Reads both gauges and writes the combined pack sample to *out (every field is written,
 * so a caller may hand over a dirty stack slot). Returns out->valid: FALSE only when
 * neither gauge answered, in which case out is zeroed. Safe to call before init (it
 * initialises on the first call) and repeatedly; there is no internal locking, so one
 * caller at a time (the hub's poll). */
BOOL dagu_fuel_gauge_poll(DaguFuelSample *out);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_FUEL_GAUGE_H */

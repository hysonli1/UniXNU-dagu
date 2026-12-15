/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Lid/clamshell publisher for dagu (Xiaomi Pad 6, SM8250-AC).
 *
 * The hall switch lives in package/Sensors/qcom/hall (DaguHall.h): it owns two TLMM
 * pins and debounces them. This module is the *policy* half: it turns a
 * debounced lid sample into
 *   - one published cell, dagu_sensors_lid_closed, for the later Touch/Display
 *     consumers (read it, do not call into this
 *     module's internals), and
 *   - the IOPMrootDomain clamshell notification plus the backlight hook, only on
 *     a real change of state.
 *
 * Nothing here touches MMIO or I2C: the backlight transfer happens inside
 * package/Backlight, on that service's workLoop, through the weak
 * dagu_backlight_lid() entry point. */
#ifndef DAGU_LID_CLAMSHELL_H
#define DAGU_LID_CLAMSHELL_H

#include "types.h"
#include "../../hub/DaguSensorTypes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The lid as the hardware sees it: 0 = open, 1 = closed. Updated with release
 * ordering by dagu_lid_clamshell_update(); consumers may read it lock-free
 * (__atomic_load_n(..., __ATOMIC_ACQUIRE)) from any kernel context.
 *
 * Weak-consumable: Touch/Display modules may declare it
 *   extern "C" volatile UINT32 dagu_sensors_lid_closed __attribute__((weak_import));
 * and skip their lid behaviour when the symbol is absent (Sensors=0 build). */
extern "C" volatile UINT32 dagu_sensors_lid_closed;

/* Forgets the told state (back to "nothing told yet") and publishes 0. Idempotent. */
VOID dagu_lid_clamshell_init(VOID);

/* Feeds one debounced sample. Call from the hall poller, any kernel context:
 * the change-only state machine, the IOPM notification and the backlight hook
 * all run on the caller's thread and none of them blocks for long. */
VOID dagu_lid_clamshell_update(const DaguHallSample *sample);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_LID_CLAMSHELL_H */

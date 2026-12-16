/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Hall switches of dagu (Xiaomi Pad 6, SM8250-AC): the lid magnet and the
 * tablet (folio-keyboard) magnet, both read as bare TLMM GPIO inputs.
 *
 * Two facts shape this header:
 *   - TLMM pads 110 and 121 are ACTIVE_LOW, so a *low* line means the magnet is
 *     in place: lid shut, or the tablet folded back. They are the only sensors
 *     this board needs for the clamshell policy (DaguLidClamshell.h consumes a
 *     DaguHallSample and publishes it to IOPMrootDomain).
 *   - TLMM 110 is shared with the NFC reader on this board, so it must be read
 *     only: the pin driver is never enabled (OE stays 0) and no other module may
 *     drive it either.
 *
 * The sample struct itself is the hub's frozen type (DaguSensorTypes.h); this
 * module is the only place that reads the pins. */
#ifndef DAGU_HALL_H
#define DAGU_HALL_H

#include "types.h"
#include "../../hub/DaguSensorTypes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Maps both pads (0x1000-byte uncached windows at dagu_tlmm_pin_base(NORTH,
 * 110/121)) and puts them in GPIO-input mode with a pull-up. Idempotent. False
 * only when a window cannot be mapped. */
BOOL dagu_hall_init(VOID);

/* One debounced reading. Fills *out (valid = false and returns false when the
 * pads are not mapped); the override below decides whether the hardware lid bit
 * or a forced value ends up in lidClosed. Callable from any kernel context. */
BOOL dagu_hall_poll(DaguHallSample *out);

/* Test/bench override of the lid decision, atomically stored:
 *   0 = automatic (the debounced hardware value), 1 = force open, 2 = force closed.
 * Anything else is clamped to 0. Not persisted; a fresh boot starts in auto. */
VOID dagu_hall_set_override(UINT8 mode);
UINT8 dagu_hall_get_override(VOID);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_HALL_H */

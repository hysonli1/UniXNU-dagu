/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Board glue for the dagu (Xiaomi Pad 6, SM8250 "kona", iPadOS 17.7.11) touch screen, as three pieces that only meet
 * through this header:
 *
 *   DaguHidInput.cpp      the owned IOHIDDevice (digitizer-only, Report ID 3, ten fingers) and dagu_hid_touch_send();
 *   DaguTouchRuntime.cpp  the kernel thread that maps GCC/TLMM/QUP/SE4, probes the HX83121A and polls it when the
 *                         interrupt line is low, calling dagu_hid_touch_send() with each decoded frame;
 *   DaguTouchProbe.cpp    the boot-arg gate (`dagu-touch=1`): registers the HID classes between preModLoad and
 *                         postModLoad, starts them and then starts the runtime thread.
 *
 * Wire and pin facts live in DaguTouchBoard.h / GeniSpi.h / Hx83121.h (owned by the hardware layer); nothing here
 * touches a register. */
#ifndef DAGU_HID_INPUT_H
#define DAGU_HID_INPUT_H
#include "types.h"
#include "Hx83121.h"

#ifdef __cplusplus
#include <IOKit/IOService.h>
extern "C" {
#endif

/* ---- the digitizer service ---- */

/* Creates the touch-only digitizer as a child of `provider` (the IOHIDResource the probe waited for) and starts
 * it. Safe to call once; true when the service is running and accepts frames. */
BOOL dagu_hid_input_start(IOService *provider);

/* Hands one decoded frame to the event driver as an input Report ID 3. Fingers that were down in the previous report
 * and are gone from this one get an explicit tip-up at their last position. Must not be called from an interrupt; the
 * poll thread calls it only. Returns the IOReturn of the transfer (kIOReturnSuccess when a report went out). */
INT32 dagu_hid_touch_send(const HxTouchFrame *frame);

/* Lifts every finger the last submitted report left down with one explicit all-up report (each at its last
 * reported position) and clears the committed state. A no-op when nothing is down. Used by the runtime when
 * the read path faults or the controller is reset, so a lost release packet cannot leave a finger stuck.
 * Must not be called from an interrupt. Returns the IOReturn of the transfer (kIOReturnSuccess when no
 * finger was down or the all-up report went out; on failure the old state is kept for a later retry). */
INT32 dagu_hid_touch_release_all(void);

/* Reports whose submitReport() failed since boot; published by the runtime as touch.report_err. */
UINT32 dagu_hid_touch_report_errors(void);

/* True once the event driver under the digitizer has matched, so reports reach backboardd and are worth sending. */
BOOL dagu_hid_ready(void);

/* The started digitizer service, the registry anchor of the usage-pair guard (DaguTouchProbe.cpp), or nullptr. */
IOService *dagu_hid_device(void);

/* Hands the pressed physical keys to the same owned device as input Report ID 2 (the Consumer collection:
 * bit 1 Power, bit 2 Volume+, bit 3 Volume-; bit 0 Menu is never produced on this board). `mask` is the settled set
 * from the PMIC debounce in DaguButtonsRuntime.cpp, so this is called on a change only and must not be called from an
 * interrupt. Returns the IOReturn of the transfer (kIOReturnNotReady until the event driver has matched). */
INT32 dagu_hid_button_send(UINT32 mask);

/* ---- the runtime thread ---- */

/* Starts the kernel thread that owns the SPI controller and the HX83121A. Idempotent; returns false only when the
 * thread could not be created. */
BOOL dagu_touch_runtime_start(void);

#ifdef __cplusplus
}
#endif
#endif /* DAGU_HID_INPUT_H */

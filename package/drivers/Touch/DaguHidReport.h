/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure report packing and lift state for the dagu digitizer (Report ID 3). Kept free of IOKit so the host
 * unit tests can drive it directly: given the last committed state and one decoded frame it produces the
 * report bytes plus the next state, and commits nothing. The caller only copies `next` over its state after
 * submitReport() returns kIOReturnSuccess, so a failed transfer never loses a pending tip-up.
 *
 * Contact identifiers are 1-based (1..10). Every non-empty Report ID 3 carries ten finger records whose
 * identifiers are a permutation of 1..10: active and tip-up entries use the identifiers they own, and the
 * idle records (TipSwitch=0, TouchValid=0, 0,0) use the remaining identifiers, so no two slots in one report
 * ever share an identifier and 0 never appears. The state arrays are indexed by report slot, not by contact
 * identifier (slots per report are bounded by DAGU_TOUCH_HID_FINGERS and identifiers only ever travel as
 * byte values), so 1..10 needs no 11-entry array. */
#ifndef DAGU_HID_REPORT_H
#define DAGU_HID_REPORT_H
#include "types.h"
#include "Hx83121.h"
#include "DaguTouchBoard.h"

#define DAGU_TOUCH_HID_FINGERS      10u
#define DAGU_TOUCH_HID_REPORT_ID    3u
/* 1 report id + 10 * 6 bytes per finger (flags, id, x lo/hi, y lo/hi) + 1 contact count. */
#define DAGU_TOUCH_HID_REPORT_BYTES (1u + DAGU_TOUCH_HID_FINGERS * 6u + 1u)

typedef struct {
    INT32  id[DAGU_TOUCH_HID_FINGERS];   /* 0 = none; 1..10 = contact id of the finger in this slot */
    UINT16 x[DAGU_TOUCH_HID_FINGERS];    /* normalised 0..32767, the last REPORTED position */
    UINT16 y[DAGU_TOUCH_HID_FINGERS];
    UINT32 count;                        /* fingers down in the last committed report */
} DaguHidTouchState;

static inline UINT16 dagu_hid_normalise(UINT32 value, UINT32 maximum)
{
    if (value >= maximum) value = maximum - 1u;
    return (UINT16)((value * 32767u) / (maximum - 1u));
}

/* Previous committed state `prev`, one decoded frame: build the Report ID 3 payload (entries = down fingers
 * followed by explicit tip-ups for identifiers that vanished) and the next state `next`. Returns the number
 * of entries, 0 when there is nothing to send (then `next` is already the cleared state). `tipUps` (optional)
 * receives the number of explicit tip-up entries generated. Pure: `prev` is never modified. */
static inline UINT32 dagu_hid_touch_pack(const DaguHidTouchState *prev, const HxTouchFrame *frame,
                                         UINT8 *report, UINT32 reportBytes, DaguHidTouchState *next,
                                         UINT32 *tipUps)
{
    if (prev == nullptr || frame == nullptr || report == nullptr || next == nullptr ||
        reportBytes < DAGU_TOUCH_HID_REPORT_BYTES)
        return 0u;
    UINT8 *entries = report + 1;
    INT32 nextId[DAGU_TOUCH_HID_FINGERS];
    UINT16 nextX[DAGU_TOUCH_HID_FINGERS];
    UINT16 nextY[DAGU_TOUCH_HID_FINGERS];
    UINT32 down = 0u;
    UINT32 slot = 0u;
    UINT32 tips = 0u;

    for (UINT32 index = 0u; index < DAGU_TOUCH_HID_FINGERS; index++) {
        const HxTouchPoint &point = frame->points[index];
        if (point.down == 0u) continue;
        /* 0 is the empty-slot marker and ids are slot + 1, so anything else cannot identify an active finger. */
        if (point.id == 0u || point.id > DAGU_TOUCH_HID_FINGERS) continue;
        BOOL duplicate = false;
        for (UINT32 k = 0u; k < down && !duplicate; k++) duplicate = nextId[k] == (INT32)point.id;
        if (duplicate) continue;
        const UINT16 x = dagu_hid_normalise(point.x, DAGU_TOUCH_MAX_X);
        const UINT16 y = dagu_hid_normalise(point.y, DAGU_TOUCH_MAX_Y);
        UINT8 *finger = entries + slot * 6u;
        finger[0] = 0x03u;   /* tip switch 1, touch valid 1 */
        finger[1] = point.id;
        finger[2] = (UINT8)(x & 0xffu);
        finger[3] = (UINT8)(x >> 8);
        finger[4] = (UINT8)(y & 0xffu);
        finger[5] = (UINT8)(y >> 8);
        nextId[down] = (INT32)point.id;
        nextX[down] = x;
        nextY[down] = y;
        down++;
        slot++;
    }

    /* Identifiers that were down and are gone: tip up at their last reported position. Matched by identifier,
     * not by slot, because the controller packs its fingers and a lift shifts the later ones down a slot. */
    for (UINT32 previous = 0u; previous < DAGU_TOUCH_HID_FINGERS; previous++) {
        const INT32 id = prev->id[previous];
        if (id <= 0 || slot >= DAGU_TOUCH_HID_FINGERS) continue;
        BOOL kept = false;
        for (UINT32 index = 0u; index < down && !kept; index++) kept = nextId[index] == id;
        if (kept) continue;
        UINT8 *finger = entries + slot * 6u;
        finger[0] = 0x02u;   /* tip switch 0, touch valid 1 */
        finger[1] = (UINT8)id;
        finger[2] = (UINT8)(prev->x[previous] & 0xffu);
        finger[3] = (UINT8)(prev->x[previous] >> 8);
        finger[4] = (UINT8)(prev->y[previous] & 0xffu);
        finger[5] = (UINT8)(prev->y[previous] >> 8);
        slot++;
        tips++;
    }

    /* Ten slots, ten distinct identifiers: after the active and tip-up entries, fill every remaining
     * idle slot with an identifier this report has not used yet (1..10). The idle record is up and
     * at the origin, so it begins/lifts nothing, but its identifier can never alias an active one
     * (the old 0 in every idle slot matched the empty marker and made IOHIDEventDriver key the
     * same contact from an idle and an active slot). */
    BOOL used[DAGU_TOUCH_HID_FINGERS + 1u] = {false};
    for (UINT32 index = 0u; index < slot; index++) used[entries[index * 6u + 1u]] = true;
    UINT32 nextUnused = 1u;
    for (UINT32 index = slot; index < DAGU_TOUCH_HID_FINGERS; index++) {
        while (nextUnused <= DAGU_TOUCH_HID_FINGERS && used[nextUnused]) nextUnused++;
        UINT8 *finger = entries + index * 6u;
        finger[0] = 0x00u;   /* tip switch 0, touch valid 0 */
        finger[1] = (UINT8)nextUnused;
        finger[2] = 0u;
        finger[3] = 0u;
        finger[4] = 0u;
        finger[5] = 0u;
        used[nextUnused] = true;
        nextUnused++;
    }

    for (UINT32 index = 0u; index < DAGU_TOUCH_HID_FINGERS; index++) {
        if (index < down) {
            next->id[index] = nextId[index];
            next->x[index] = nextX[index];
            next->y[index] = nextY[index];
        } else {
            next->id[index] = 0;
            next->x[index] = 0u;
            next->y[index] = 0u;
        }
    }
    next->count = down;
    if (slot == 0u) return 0u;   /* nothing to say and nothing to lift */

    report[0] = (UINT8)DAGU_TOUCH_HID_REPORT_ID;
    report[1u + DAGU_TOUCH_HID_FINGERS * 6u] = (UINT8)slot;
    if (tipUps != nullptr) *tipUps = tips;
    return slot;
}

#endif /* DAGU_HID_REPORT_H */

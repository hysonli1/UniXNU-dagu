// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hall switches of dagu (Xiaomi Pad 6, SM8250-AC): one TLMM pad for the lid
// magnet (110) and one for the tablet/folio magnet (121), both ACTIVE_LOW and
// both read-only.
//
// Why a pad read instead of an SLPI sensor: the lid has to be known before the
// display stack is up and it must survive suspend, so the magnet stays a plain
// GPIO. Sequencing, once, on the first init/poll:
//   config bare GPIO input with a pull-up: func 0 (gpio), pull 3 (up), drive 0
//          (2 mA), OE 0. GPIO 110 is shared with the NFC reader, so the output
//          driver must stay off -- the pad is never driven, and no other pad's
//          pinctrl state is replayed from here;
//   read   the pad's level (TLMM IO bit 0), ACTIVE_LOW: low = magnet in place;
//   debounce 3 identical samples before a change is believed. The magnet is
//          mechanical and the line rings while the folio moves.
//
// Who owns the register accesses: package/_Qcom/pinctrl (QcomTlmm). This file used to open its own
// IOMemoryMap per pad and write a whole ctl word; both are gone. QcomTlmm maps the 4 KiB page per
// pad, and its read-modify-write preserves every ctl bit above bit 9 -- which on a kona pad with
// egpio is the egpio present/enable pair, and on the rest is state that reads back non-zero. That
// is not a refactor detail: a whole-word write of `pull | func | drive` silently clears those
// bits, and the symptom is a pin that reads as never asserted.
//
// The pin facts (DAGU_HALL_LID_GPIO / DAGU_HALL_TABLET_GPIO) stay in DaguHallCore.h; the tile is
// the one board fact this file still names, because that header is deliberately hardware-free.
#include <IOKit/IOLib.h>
#include "types.h"
#include "debug/DebugUtil.h"
#include "hwmonitor/HWMonitor.h"
#include "soc/Qcom/pinctrl/QcomTlmm.h"
#include "../../hub/DaguSensorTypes.h"
#include "DaguHallCore.h"
#include "DaguHall.h"

/* The lid / tablet pads (110, 121) sit in the TLMM north bank. The wireless charging cover pair is
 * in the WEST bank -- 0x0F188000 for GPIO 136 and 0x0F18A000 for GPIO 138 -- and must never be read
 * through the north tile, which would silently sample two unrelated pads at the same offsets. */
#define DAGU_HALL_LID_TILE QCOM_TLMM_NORTH
#define DAGU_HALL_TABLET_TILE QCOM_TLMM_NORTH
#define DAGU_HALL_WCOVER3_TILE QCOM_TLMM_WEST
#define DAGU_HALL_WCOVER4_TILE QCOM_TLMM_WEST

/* Bare GPIO, pulled up, 2 mA, input. The three values that matter:
 *   - function slot 0 (gpio), because neither pad has an alternate mux on this board;
 *   - pull 3 = PULL_UP. 2 is KEEPER on this controller, which holds the last driven level and
 *     leaves an unconnected pad floating -- a missing magnet would then read as "magnet present"
 *     and switch the backlight off;
 *   - OE 0, because GPIO 110 is shared with the NFC reader: enabling the output driver from here
 *     would fight whatever the NFC stack left on the pad. */
#define DAGU_HALL_PAD_FUNC 0u
#define DAGU_HALL_PAD_PULL QCOM_TLMM_PULL_UP
#define DAGU_HALL_PAD_DRIVE QCOM_TLMM_DRV_2MA
#define DAGU_HALL_PAD_OE FALSE

namespace {

/* Set once the lid pad is configured. The tablet pad may be missing without blocking the lid (D4). */
BOOL gPadsReady = false;
BOOL gTabletReady = false;

/* Test/bench override: 0 auto, 1 force open, 2 force closed. */
volatile UINT8 gOverrideMode = 0u;

/* Debounce state. DaguHallCore.h owns the rule (three identical samples, the first sample seeds the
 * baseline instead of counting as a change); this is the POD that carries it, so no static
 * constructor runs at boot. */
DaguHallDebouncer gDebounce;

/* ACTIVE_LOW on both pads: a low line means the magnet is in place. */
BOOL asserted(BOOL high)
{
    return (high != FALSE) ? FALSE : TRUE;
}

/* One pad configuration, failing loudly and touch-nothing. Shared by every pad this file reads
 * (both tiles) so the red lines above cannot be applied to only one of them.
 *
 * `optional` picks the noise level, not the behaviour: the lid pad is required by the display stack
 * and logs LOG_ERROR (the tablet pad keeps the same level, so its boot log does not change), while
 * the wireless-cover pads are optional hardware and log exactly one LOG_WARN. Either way the pad is
 * left untouched on failure. */
BOOL configurePad(UINT32 tile, UINT32 gpio, const char *name, BOOL optional)
{
    if (qcomTlmmConfig(tile, gpio, DAGU_HALL_PAD_FUNC, DAGU_HALL_PAD_PULL, DAGU_HALL_PAD_DRIVE,
                       DAGU_HALL_PAD_OE) == FALSE) {
        const unsigned long long base = (unsigned long long)qcomTlmmPinBase(tile, gpio);
        if (optional) {
            LOG_WARN(TAG_SENSOR, SENSOR_HALL, "%s pad %u@0x%llx could not be configured\n", name,
                     (UINT32)gpio, base);
        } else {
            LOG_ERROR(TAG_SENSOR, SENSOR_HALL, "%s pad %u@0x%llx could not be configured\n", name,
                      (UINT32)gpio, base);
        }
        return false;
    }
    return true;
}

/* ---- wireless charging cover (GPIO 136 / 138, TLMM WEST) ------------------ */

/* Everything below is the cover pair's own state: its readiness flags, its debouncer, its publish
 * handles and the copy the query API reads. None of it is visible to the lid path -- the two
 * channels share no bit, no mask and no debouncer, so a cover pad that never came up cannot change
 * what DaguHallSample says about the lid. */
BOOL gWcover3Ready = false;
BOOL gWcover4Ready = false;
BOOL gWcoverAttempted = false; /* one-shot: a failed optional pad is logged once, not per poll */
BOOL gWcoverSeeded = false;    /* the first settled pair is published once even though it is no edge */
DaguHallDebouncer gWcoverDebounce;
HwMonHandle gWcover3Handle = HW_MON_INVALID_HANDLE;
HwMonHandle gWcover4Handle = HW_MON_INVALID_HANDLE;

/* Seqlock over the last sampled pair for dagu_hall_get_wireless_cover(): odd while a write is in
 * flight, so a reader in another context never mixes fields from two polls. */
volatile UINT32 gWcoverSeq = 0u;
DaguHallWirelessCoverSample gWcoverLast;

constexpr CHAR8 kSensorGroup[] = "sensor";
constexpr CHAR8 kNodeWcover3[] = "sensor.hall.wcover3";
constexpr CHAR8 kNodeWcover4[] = "sensor.hall.wcover4";

/* One DETAIL value slot in the "sensor" group. DETAIL keeps a default `hwmon.read` exactly as quiet
 * as before this pair existed; `hwmon.mask sensor 3` opens it together with the lid pair. */
HwMonHandle RegisterWcoverSlot(const CHAR8 *path)
{
    HwMonValueDesc desc{};
    desc.path = path;
    desc.group = kSensorGroup;
    desc.unit = nullptr;
    desc.kind = HW_MON_U64;
    desc.level = HW_MON_LVL_DETAIL;
    desc.perms = HW_MON_PERM_R;
    desc.multi_writer = 0u;
    desc.write_fn = nullptr;
    desc.ctx = nullptr;
    return hw_mon_register_value(&desc);
}

/* A missing slot must never take the collector down: publish is a no-op on an invalid handle. */
VOID PublishWcover(HwMonHandle handle, UINT8 level)
{
    if (handle != HW_MON_INVALID_HANDLE) {
        (VOID)hw_mon_publish_u64(handle, (UINT64)level);
    }
}

VOID StoreWcoverSample(const DaguHallWirelessCoverSample &sample)
{
    const UINT32 seq = __atomic_load_n(&gWcoverSeq, __ATOMIC_RELAXED);
    __atomic_store_n(&gWcoverSeq, seq + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    gWcoverLast = sample;
    __atomic_store_n(&gWcoverSeq, seq + 2u, __ATOMIC_RELEASE);
}

BOOL LoadWcoverSample(DaguHallWirelessCoverSample *out)
{
    for (UINT32 i = 0u; i < 8u; ++i) {
        const UINT32 before = __atomic_load_n(&gWcoverSeq, __ATOMIC_ACQUIRE);
        if ((before & 1u) != 0u) {
            continue; /* a poll is mid-write: retry instead of copying a torn pair */
        }
        const DaguHallWirelessCoverSample copy = gWcoverLast;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&gWcoverSeq, __ATOMIC_RELAXED) == before) {
            *out = copy;
            return copy.valid;
        }
    }
    return false;
}

/* Configures the cover pair and registers its two DETAIL slots, once.
 *
 * Deliberately independent of the lid: it has its own one-shot flag, every failure is a single log
 * line, and dagu_hall_init() calls it before touching the lid pad. A dead cover pad therefore cannot
 * delay or fail the lid, and the slots exist even with no pad at all -- a node that never publishes
 * reads as "no sample", which is honest, whereas a missing node would look like a missing feature. */
VOID InitWirelessCover(VOID)
{
    if (gWcoverAttempted) {
        return;
    }
    gWcoverAttempted = true;

    gWcover3Ready =
        configurePad(DAGU_HALL_WCOVER3_TILE, DAGU_HALL_WCOVER3_GPIO, "wcover3", TRUE);
    gWcover4Ready =
        configurePad(DAGU_HALL_WCOVER4_TILE, DAGU_HALL_WCOVER4_GPIO, "wcover4", TRUE);

    gWcover3Handle = RegisterWcoverSlot(kNodeWcover3);
    gWcover4Handle = RegisterWcoverSlot(kNodeWcover4);
    if ((gWcover3Handle == HW_MON_INVALID_HANDLE) || (gWcover4Handle == HW_MON_INVALID_HANDLE)) {
        LOG_WARN(TAG_SENSOR, SENSOR_HALL, "sensor.hall.wcover slots unavailable (registry full?)\n");
    }

    dagu_hall_debouncer_reset(&gWcoverDebounce);

    if (gWcover3Ready && gWcover4Ready) {
        LOG_INFO(TAG_SENSOR, SENSOR_HALL, "wcover pads ready (west 136@0x%llx 138@0x%llx, raw levels)\n",
                 (unsigned long long)qcomTlmmPinBase(DAGU_HALL_WCOVER3_TILE, DAGU_HALL_WCOVER3_GPIO),
                 (unsigned long long)qcomTlmmPinBase(DAGU_HALL_WCOVER4_TILE, DAGU_HALL_WCOVER4_GPIO));
    }
}

/* One read of the cover pair, debounced and published. Read-only on the pads and silent on failure:
 * this rides dagu_hall_poll()'s 10 ms heartbeat but can never change what the lid path decides, so
 * every early return here is a skipped sample, never an error the caller has to handle. */
VOID PollWirelessCover(VOID)
{
    /* Both or neither: a single mapped pad would make "level 0" ambiguous between a real low line and
     * a pad that is not there, so the pair only reports when both pads came up. */
    if (!gWcover3Ready || !gWcover4Ready) {
        return;
    }

    BOOL high3 = FALSE;
    BOOL high4 = FALSE;
    if (qcomTlmmReadIn(DAGU_HALL_WCOVER3_TILE, DAGU_HALL_WCOVER3_GPIO, &high3) == FALSE) {
        return;
    }
    if (qcomTlmmReadIn(DAGU_HALL_WCOVER4_TILE, DAGU_HALL_WCOVER4_GPIO, &high4) == FALSE) {
        return;
    }

    DaguHallWirelessCoverSample sample{};
    const BOOL changed = dagu_hall_wcover_step(&gWcoverDebounce, (high3 != FALSE) ? 1u : 0u,
                                               (high4 != FALSE) ? 1u : 0u, &sample);
    if (!sample.valid) {
        return;
    }

    StoreWcoverSample(sample);

    /* Publish on a settled edge, plus the very first settled pair: the seed is not an edge, so without
     * that one publish the slots would stay empty until the cover moved once. */
    if (changed || !gWcoverSeeded) {
        gWcoverSeeded = true;
        PublishWcover(gWcover3Handle, sample.level3);
        PublishWcover(gWcover4Handle, sample.level4);
        if (changed) {
            LOG_DEBUG(TAG_SENSOR, SENSOR_HALL, "wcover settled raw3=%u level3=%u raw4=%u level4=%u\n",
                      (UINT32)sample.raw3, (UINT32)sample.level3, (UINT32)sample.raw4,
                      (UINT32)sample.level4);
        }
    }
}

} // namespace

BOOL dagu_hall_init(VOID)
{
    if (gPadsReady) return true;

    /* The wireless charging cover pair comes first, on its own one-shot flag: it is optional hardware
     * and this ordering is what keeps a cover pad that fails to configure from delaying, or ever
     * failing, the lid pad below. */
    InitWirelessCover();

    /* The lid pad is the one the display stack cannot work without; the tablet/folio pad only adds
     * context. A failed tablet configure is therefore logged once and skipped instead of taking the
     * lid down with it -- the poll then reports tablet mode as off (D4). */
    if (!configurePad(DAGU_HALL_LID_TILE, DAGU_HALL_LID_GPIO, "lid", FALSE)) {
        return false;
    }

    gTabletReady = configurePad(DAGU_HALL_TABLET_TILE, DAGU_HALL_TABLET_GPIO, "tablet", FALSE);
    if (!gTabletReady) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HALL, "tablet pad kept out of the poll; lid kept alone\n");
    }

    /* The boot state, once: the ctl word the RMW left behind and the level each pad reads. The
     * level is the only thing the policy uses; ctl is here because a pull that did not take is the
     * difference between a working lid and a lid that reports "closed" forever. */
    UINT32 lidCtl = 0u;
    UINT32 tabletCtl = 0u;
    BOOL lidHigh = FALSE;
    BOOL tabletHigh = FALSE;

    if (qcomTlmmReadCtl(DAGU_HALL_LID_TILE, DAGU_HALL_LID_GPIO, &lidCtl) == FALSE) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HALL, "lid pad ctl not readable\n");
        return false;
    }
    (VOID)qcomTlmmReadIn(DAGU_HALL_LID_TILE, DAGU_HALL_LID_GPIO, &lidHigh);
    if (gTabletReady) {
        (VOID)qcomTlmmReadCtl(DAGU_HALL_TABLET_TILE, DAGU_HALL_TABLET_GPIO, &tabletCtl);
        (VOID)qcomTlmmReadIn(DAGU_HALL_TABLET_TILE, DAGU_HALL_TABLET_GPIO, &tabletHigh);
    }

    LOG_DEBUG(TAG_SENSOR, SENSOR_HALL,
              "lid %u@0x%llx ctl=0x%08x level=%u | tablet %u@0x%llx ctl=0x%08x level=%s\n",
              (UINT32)DAGU_HALL_LID_GPIO,
              (unsigned long long)qcomTlmmPinBase(DAGU_HALL_LID_TILE, DAGU_HALL_LID_GPIO), lidCtl,
              (UINT32)(lidHigh ? 1u : 0u), (UINT32)DAGU_HALL_TABLET_GPIO,
              (unsigned long long)qcomTlmmPinBase(DAGU_HALL_TABLET_TILE, DAGU_HALL_TABLET_GPIO),
              tabletCtl,
              !gTabletReady ? "unmapped" : ((tabletHigh != FALSE) ? "high" : "low"));

    /* One concise line: the bench needs the boot state, not the register dump. */
    LOG_INFO(TAG_SENSOR, SENSOR_HALL, "pads ready, lid %s tablet %s\n",
             asserted(lidHigh) ? "closed" : "open",
             !gTabletReady ? "unmapped" : (asserted(tabletHigh) ? "on" : "off"));

    gPadsReady = true;
    /* The core seeds its baseline from the first sample, so a board that boots with
     * the lid shut reports "closed" without inventing a transition. */
    dagu_hall_debouncer_reset(&gDebounce);
    return true;
}

BOOL dagu_hall_poll(DaguHallSample *out)
{
    if (out == nullptr) return false;

    out->valid = false;
    out->lidClosed = false;
    out->tabletMode = false;
    out->overrideMode = 0u;
    out->rawLid = 0u;
    out->rawTablet = 0u;

    if (!dagu_hall_init()) return false;

    /* The cover pair rides the same 10 ms heartbeat but keeps its own debouncer and its own slots.
     * Polled before the lid reads so a lid read failure can never also freeze the cover. */
    PollWirelessCover();

    BOOL lidHigh = FALSE;
    BOOL tabletHigh = FALSE;

    if (qcomTlmmReadIn(DAGU_HALL_LID_TILE, DAGU_HALL_LID_GPIO, &lidHigh) == FALSE) return false;
    /* A pad that never came up reads as open (high), never as asserted: a failed read must not look
     * like a magnet. */
    if (!gTabletReady || (qcomTlmmReadIn(DAGU_HALL_TABLET_TILE, DAGU_HALL_TABLET_GPIO, &tabletHigh) ==
                          FALSE)) {
        tabletHigh = TRUE;
    }

    const BOOL settled = dagu_hall_debounce_step(&gDebounce, asserted(lidHigh),
                                                 (gTabletReady != FALSE) && asserted(tabletHigh));
    if (settled) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_HALL, "settled lid=%u tablet=%u\n",
                  (UINT32)dagu_hall_mask_lid_closed(gDebounce.stableMask),
                  (UINT32)dagu_hall_mask_tablet_mode(gDebounce.stableMask));
    }

    /* The lid override wins over the debounced hardware bit; the tablet bit has
     * no override -- nothing asks for a folded-back folio. */
    const UINT8 mode = dagu_hall_get_override();
    BOOL lidClosed = dagu_hall_mask_lid_closed(gDebounce.stableMask);
    if (mode == 1u) {
        lidClosed = false;
    } else if (mode == 2u) {
        lidClosed = true;
    }

    out->valid = true;
    out->lidClosed = lidClosed;
    out->tabletMode = dagu_hall_mask_tablet_mode(gDebounce.stableMask);
    out->overrideMode = mode;
    out->rawLid = (UINT32)(lidHigh ? 1u : 0u);
    out->rawTablet = (UINT32)(tabletHigh ? 1u : 0u);
    return true;
}

extern "C" VOID dagu_hall_set_override(UINT8 mode)
{
    if (mode > 2u) mode = 0u;
    const UINT8 previous = __atomic_exchange_n(&gOverrideMode, mode, __ATOMIC_ACQ_REL);
    if (previous != mode) {
        LOG_DEBUG(TAG_SENSOR, SENSOR_HALL, "lid override %u -> %u\n", (UINT32)previous, (UINT32)mode);
    }
}

extern "C" UINT8 dagu_hall_get_override(VOID)
{
    return __atomic_load_n(&gOverrideMode, __ATOMIC_ACQUIRE);
}

extern "C" BOOL dagu_hall_get_wireless_cover(DaguHallWirelessCoverSample *out)
{
    if (out == nullptr) return false;
    out->valid = false;
    out->level3 = 0u;
    out->level4 = 0u;
    out->raw3 = 0u;
    out->raw4 = 0u;

    /* Read-only: no pad access, no init. Before the first settled sample (or when the cover pads are
     * absent) the answer is FALSE with a zeroed struct, which is distinguishable from "sampled low". */
    return LoadWcoverSample(out);
}

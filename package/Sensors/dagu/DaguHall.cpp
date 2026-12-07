// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hall switches of dagu (Xiaomi Pad 6, SM8250-AC): one TLMM pad for the lid
// magnet (110) and one for the tablet/folio magnet (121), both ACTIVE_LOW and
// both read-only.
//
// Why a pad read instead of an SLPI sensor: the lid has to be known before the
// display stack is up and it must survive suspend, so the magnet stays a plain
// GPIO. Sequencing, once, on the first init/poll:
//   map    each pad's own 0x1000-byte register block, uncached (TLMM NORTH tile:
//          dagu_tlmm_pin_base(DAGU_TLMM_NORTH, 110) = 0x0f96e000,
//          ... (DAGU_TLMM_NORTH, 121) = 0x0f979000);
//   config bare GPIO input with a pull-up: func 0 (gpio), pull 3 (up), drive 0
//          (2 mA), OE 0. GPIO 110 is shared with the NFC reader, so the output
//          driver must stay off -- every write here is ctl-only;
//   debounce 3 identical samples before a change is believed. The magnet is
//          mechanical and the line rings while the folio moves.
//
// Register facts come from common/qcom/Sm8250Qcom.h and the frozen pin facts from
// DaguHallCore.h (DaguSensorTypes.h carries the sample struct); nothing in this
// file hardcodes a register offset.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "types.h"
#include "DebugUtil/DebugUtil.h"
#include "Sm8250Qcom.h"
#include "DaguSensorTypes.h"
#include "DaguHallCore.h"
#include "DaguHall.h"

/* DaguHallCore.h owns the pin facts (DAGU_HALL_LID_GPIO / DAGU_HALL_TABLET_GPIO).
 * Both pads sit in the TLMM north bank on this board, which that header does not
 * name, so the tile is the one board fact repeated here. */
#define DAGU_HALL_LID_TILE DAGU_TLMM_NORTH
#define DAGU_HALL_TABLET_TILE DAGU_TLMM_NORTH

namespace {


/* One physical window, uncached: reads and writes go straight to the pad. */
struct Window {
    IOMemoryMap *mapping;
    volatile UINT32 *va;
};

/* One GPIO block: its ctl word and its IO word. */
struct Pin {
    Window block;
};

/* Zero-initialized: no static constructor, nothing runs before the kernel is up. */
Pin gLidPin;
Pin gTabletPin;

/* Set once the lid pad is mapped. The tablet pad may be missing without blocking the lid (D4). */
BOOL gPadsReady = false;

/* Test/bench override: 0 auto, 1 force open, 2 force closed. */
volatile UINT8 gOverrideMode = 0u;

/* Debounce state. DaguHallCore.h owns the rule (three identical samples, the first
 * sample seeds the baseline instead of counting as a change); this is the POD that
 * carries it, so no static constructor runs at boot. */
DaguHallDebouncer gDebounce;

BOOL mapWindow(Window &window, UINT64 base, UINT64 bytes)
{
    IOMemoryDescriptor *memory =
        IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)base, (IOByteCount)bytes, kIODirectionNone);
    if (memory == nullptr) return false;
    window.mapping = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    window.va = window.mapping != nullptr ? reinterpret_cast<volatile UINT32 *>(window.mapping->getVirtualAddress())
                                          : nullptr;
    return window.va != nullptr;
}

UINT32 rd(const Window &window, UINT32 reg)
{
    return window.va[reg / 4u];
}

VOID wr(const Window &window, UINT32 reg, UINT32 value)
{
    window.va[reg / 4u] = value;
    /* Device registers: the pad must not see the next access before this one landed. */
    __asm__ volatile("dsb sy" ::: "memory");
}

/* ACTIVE_LOW on both pads: a low line means the magnet is in place. */
BOOL asserted(UINT32 in)
{
    return (in & DAGU_TLMM_IO_IN) == 0u;
}


} // namespace

BOOL dagu_hall_init(VOID)
{
    if (gPadsReady) return true;

    /* The lid pad is the one the display stack cannot work without; the tablet/folio pad only adds
     * context. A failed tablet map is therefore logged once and skipped instead of taking the lid
     * down with it -- the poll then reports tablet mode as off (D4). */
    const UINT64 lidBase = dagu_tlmm_pin_base(DAGU_HALL_LID_TILE, DAGU_HALL_LID_GPIO);
    if (!mapWindow(gLidPin.block, lidBase, (UINT64)DAGU_TLMM_GPIO_STRIDE)) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HALL, "lid pad 0x%llx not mapped\n", (unsigned long long)lidBase);
        return false;
    }

    const UINT64 tabletBase = dagu_tlmm_pin_base(DAGU_HALL_TABLET_TILE, DAGU_HALL_TABLET_GPIO);
    const BOOL tabletReady = mapWindow(gTabletPin.block, tabletBase, (UINT64)DAGU_TLMM_GPIO_STRIDE);
    if (!tabletReady) {
        LOG_ERROR(TAG_SENSOR, SENSOR_HALL, "tablet pad 0x%llx not mapped; lid kept alone\n",
                  (unsigned long long)tabletBase);
    }

    /* func 0 = gpio, pull 3 = up (kona TLMM: 0 none, 1 down, 2 keeper, 3 up), drive 0 = 2 mA,
     * output 0 = input. GPIO 110 is shared with NFC: its output driver is never enabled from here.
     * The real pull-up is what keeps an unconnected pad high, so a missing magnet cannot read as
     * "magnet present" and switch the backlight off. */
    wr(gLidPin.block, DAGU_TLMM_CTL, dagu_tlmm_pin_cfg(0u, DAGU_TLMM_PULL_UP, 0u, 0));
    if (tabletReady) {
        wr(gTabletPin.block, DAGU_TLMM_CTL, dagu_tlmm_pin_cfg(0u, DAGU_TLMM_PULL_UP, 0u, 0));
    }

    const UINT32 lidCtl = rd(gLidPin.block, DAGU_TLMM_CTL);
    const UINT32 lidIo = rd(gLidPin.block, DAGU_TLMM_IO);
    const UINT32 tabletCtl = tabletReady ? rd(gTabletPin.block, DAGU_TLMM_CTL) : 0u;
    const UINT32 tabletIo = tabletReady ? rd(gTabletPin.block, DAGU_TLMM_IO) : DAGU_TLMM_IO_IN;

    LOG_DEBUG(TAG_SENSOR, SENSOR_HALL,
              "lid %u@0x%llx ctl=0x%08x io=0x%08x | tablet %u@0x%llx ctl=0x%08x io=0x%08x\n",
              (UINT32)DAGU_HALL_LID_GPIO, (unsigned long long)lidBase, lidCtl, lidIo,
              (UINT32)DAGU_HALL_TABLET_GPIO, (unsigned long long)tabletBase, tabletCtl, tabletIo);

    /* One concise line: the bench needs the boot state, not the register dump. */
    LOG_INFO(TAG_SENSOR, SENSOR_HALL, "pads ready, lid %s tablet %s\n",
             asserted(lidIo) ? "closed" : "open",
             !tabletReady ? "unmapped" : (asserted(tabletIo) ? "on" : "off"));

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

    const BOOL tabletReady = gTabletPin.block.va != nullptr;
    const UINT32 lidIn = rd(gLidPin.block, DAGU_TLMM_IO) & DAGU_TLMM_IO_IN;
    /* An unmapped tablet pad reads as open, never as asserted: a zeroed word must not look like a magnet. */
    const UINT32 tabletIn =
        tabletReady ? (rd(gTabletPin.block, DAGU_TLMM_IO) & DAGU_TLMM_IO_IN) : DAGU_TLMM_IO_IN;

    const BOOL settled =
        dagu_hall_debounce_step(&gDebounce, asserted(lidIn), tabletReady && asserted(tabletIn));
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
    out->rawLid = lidIn;
    out->rawTablet = tabletIn;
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

// SPDX-License-Identifier: BSD-2-Clause-Patent
// The dagu touch screen's runtime (Xiaomi Pad 6, SM8250-AC): one kernel thread owns the QUPv3 wrap-0 serial
// engine 4 (SPI, spi@990000), the HX83121A controller behind it and the interrupt line, and hands every
// decoded frame to the owned digitizer (DaguHidInput.cpp) through dagu_hid_touch_send().
//
// Sequence, once, at the thread's start:
//   clocks   vote every wrap-0 QUP branch on through the one GCC register and wait until they run;
//   pins     GPIO 8..11 -> qup4 (function 1, 6 mA, no pull), GPIO 39 -> input with pull-up (the controller's
//            open-drain attention line; fdt.dts ts_active is bias-pull-up), GPIO 100 -> output (reset, active
//            low, left as the boot loader left it);
//   engine   map the QUP wrapper and SE4, program FIFO mode, 4 MHz from the 19.2 MHz GPLL0 reference, SPI mode 3;
//   probe    hx83121_probe() against the running controller. Only when that fails is the reset line pulsed
//            (low 5 ms, high 60 ms) and the probe retried once: the boot loader (or Android) may already have
//            loaded the controller, and resetting it unconditionally would throw that state away.
// Then it polls: every 2 ms it reads GPIO 39; while the line is low the controller has a packet, so up to four
// 68-byte event packets are drained per assertion and, when valid, sent on. A failed SPI read is retried a few
// times, consecutive faults lift the fingers explicitly, and a dead bus resets and re-probes the controller
// instead of ending the thread. The interrupt line is polled, not routed to a GIC interrupt:
// this kernel does not own the controller's GPIO interrupt, and a poll every 2 ms costs less than a spurious
// interrupt storm through a pin whose function nobody has claimed.
//
// Every hardware fact now comes from a shared authority, none of it from this file:
//   clocks   qcomGccVoteSet() (package/_Qcom/clk) -- the one place in the tree that read-modify-writes the
//            shared QUP vote register, so this driver cannot clear a neighbour's branch (it has no clear path);
//   pins     qcomTlmmConfig()/qcomTlmmSetOut()/qcomTlmmReadIn() (package/_Qcom/pinctrl) -- the ctl word is an
//            in-lock RMW of bits 9:0, so the egpio bits above them survive and DAGU_TOUCH_PULL_UP is the real
//            pull-up (3), not the keeper this board used to write (bug D6-2);
//   engine   qcom_geni_spi_*() (package/_Qcom/geni) -- the shared SE core plus the SPI master, i.e. the same
//            implementation the I2C and Bluetooth drivers run.
// The board rows (window addresses, GPIO numbers, the vote mask, the panel size) are in DaguTouchBoard.h; the
// wire protocol in Hx83121.h. Nothing here hardcodes a pin, a vote bit or a controller command.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "types.h"
#include "debug/DebugUtil.h"
#include "hwmonitor/HWMonitor.h"
#include "soc/Qcom/clk/QcomClk.h"
#include "soc/Qcom/geni/QcomGeniSpi.h"
#include "soc/Qcom/pinctrl/QcomTlmm.h"
#include "DaguTouchBoard.h"
#include "Hx83121.h"
#include "DaguHidInput.h"

namespace {

/* GPLL0: the always-on reference the GENI engines divide for SCLK. */
constexpr UINTN kSeRefClockHz = 19200000u;
/* Poll period of the attention line and the settle time after a pulsed reset. */
constexpr UINT32 kPollMs = 2u;
constexpr UINT32 kResetLowMs = 5u;
constexpr UINT32 kResetHighMs = 60u;
/* The first frames of a touching session are logged for the bench; after that only errors are. */
constexpr UINT32 kLoggedFrames = 5u;
/* Consecutive SPI failures that trigger a controller reset + re-probe (the thread never exits; the reset
 * path has its own backoff so a dead bus cannot spin the core). */
constexpr UINT32 kMaxReadErrors = 50u;
/* Transient read retries per event fetch (the vendor platform layer retries the SPI read a few times). */
constexpr UINT32 kReadRetries = 3u;
constexpr UINT32 kReadRetryDelayUs = 200u;
/* Consecutive fault frames after which every finger is explicitly lifted (stops a stuck contact). */
constexpr UINT32 kReleaseAfterFaults = 5u;
/* Consecutive all-zero / checksum-bad frames that trigger a controller reset. */
constexpr UINT32 kMaxInvalidFrames = 10u;
/* Frames drained per attention assertion: the 2 ms poll floor is the CPU guarantee, this covers a line that
 * stays low across packets (and a level-stuck line). */
constexpr UINT32 kMaxFramesPerWake = 4u;
/* Backoff after a failed re-probe, growing per consecutive failure up to the cap. */
constexpr UINT32 kRecoverBackoffMs = 150u;
constexpr UINT32 kRecoverBackoffCapMs = 2000u;
constexpr UINT32 kLoggedRecoveries = 5u;
constexpr UINT64 kTouchActivePublishStepMs = 20u;
constexpr const CHAR8 *kTouchGroup = "touch";
constexpr const CHAR8 *kTouchLastActivePath = "touch.last_active_ms";

HwMonHandle gTouchActiveHandle = HW_MON_INVALID_HANDLE;
HwMonHandle gTouchFramesHandle = HW_MON_INVALID_HANDLE;
HwMonHandle gTouchInvalidHandle = HW_MON_INVALID_HANDLE;
HwMonHandle gTouchErrorsHandle = HW_MON_INVALID_HANDLE;
HwMonHandle gTouchResetsHandle = HW_MON_INVALID_HANDLE;
HwMonHandle gTouchOverEdgeHandle = HW_MON_INVALID_HANDLE;
HwMonHandle gTouchReportErrHandle = HW_MON_INVALID_HANDLE;
UINT64 gLastTouchActivePubMs = 0u;
UINT64 gTouchOverEdge = 0u;

UINT64 touchNowMs(VOID)
{
    UINT64 ns = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

VOID initTouchActivityMonitor(VOID)
{
    /* Consumer modules (CPU DVFS, GPU DCVS) read touch.last_active_ms via HWMonitor;
     * open the touch group's DETAIL mask (OR) so publishes are never silently dropped. */
    const UINT32 mask = hw_mon_get_mask(kTouchGroup);
    (VOID)hw_mon_set_mask(kTouchGroup, mask | HW_MON_LVL_DETAIL);

    HwMonValueDesc desc = {};
    desc.path = kTouchLastActivePath;
    desc.group = kTouchGroup;
    desc.unit = "ms";
    desc.kind = HW_MON_U64;
    desc.level = HW_MON_LVL_DETAIL;
    desc.multi_writer = FALSE;
    gTouchActiveHandle = hw_mon_register_value(&desc);
    gLastTouchActivePubMs = 0u;

    /* Lightweight read-only counters for the bench: `hwmon.read touch.` shows them next to last_active_ms. */
    static const CHAR8 *const kCounterPaths[] = {
        "touch.frames",  "touch.invalid", "touch.errors", "touch.resets", "touch.over_edge", "touch.report_err",
    };
    HwMonHandle *const handles[] = {
        &gTouchFramesHandle, &gTouchInvalidHandle, &gTouchErrorsHandle,
        &gTouchResetsHandle, &gTouchOverEdgeHandle, &gTouchReportErrHandle,
    };
    for (UINTN index = 0; index < sizeof handles / sizeof handles[0]; index++) {
        HwMonValueDesc counter = {};
        counter.path = kCounterPaths[index];
        counter.group = kTouchGroup;
        counter.unit = "";
        counter.kind = HW_MON_U64;
        counter.level = HW_MON_LVL_DETAIL;
        counter.multi_writer = FALSE;
        *handles[index] = hw_mon_register_value(&counter);
    }
    gTouchOverEdge = 0u;
}

VOID publishTouchActive(VOID)
{
    if (gTouchActiveHandle == HW_MON_INVALID_HANDLE) return;
    const UINT64 nowMs = touchNowMs();
    if (nowMs >= gLastTouchActivePubMs &&
        (nowMs - gLastTouchActivePubMs) < kTouchActivePublishStepMs) {
        return;
    }
    gLastTouchActivePubMs = nowMs;
    (VOID)hw_mon_publish_u64(gTouchActiveHandle, nowMs);
}

/* Publishes the poll-thread counters (plus the HID report-error count and the accepted-with-slack points). */
VOID publishTouchCounters(UINT32 frames, UINT32 invalid, UINT32 errors, UINT32 resets)
{
    (VOID)hw_mon_publish_u64(gTouchFramesHandle, frames);
    (VOID)hw_mon_publish_u64(gTouchInvalidHandle, invalid);
    (VOID)hw_mon_publish_u64(gTouchErrorsHandle, errors);
    (VOID)hw_mon_publish_u64(gTouchResetsHandle, resets);
    (VOID)hw_mon_publish_u64(gTouchOverEdgeHandle, gTouchOverEdge);
    (VOID)hw_mon_publish_u64(gTouchReportErrHandle, dagu_hid_touch_report_errors());
}

/* One physical window, uncached: reads and writes go straight to the device. */
struct Window {
    IOMemoryMap *mapping;
    volatile UINT32 *va;
};

BOOL mapWindow(Window &window, UINT64 base, UINT64 bytes)
{
    IOMemoryDescriptor *memory =
        IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)base, (IOByteCount)bytes, kIODirectionNone);
    if (memory == nullptr) return false;
    window.mapping = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    window.va = window.mapping ? reinterpret_cast<volatile UINT32 *>(window.mapping->getVirtualAddress())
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
    /* Device registers: the engine must not see the next access before this one landed. */
    __asm__ volatile("dsb sy" ::: "memory");
}

/* One pad, through the shared pin controller: func slot, pull, drive code, output enable. The
 * qcomTlmmConfig() read-modify-write is what keeps the egpio/reserved bits above bit 9 intact. */
BOOL configurePin(UINT32 tile, UINT32 gpio, UINT32 func, UINT32 pull, UINT32 drive, BOOL output)
{
    if (!qcomTlmmConfig(tile, gpio, func, pull, drive, output)) {
        LOG_ERROR(TAG_TOUCH, TOUCH_RT, "GPIO %u ctl not programmed (tile 0x%x)\n", gpio, tile);
        return false;
    }
    return true;
}

/* Everything this thread owns; it lives for the boot (the engine cannot be torn down safely). */
struct Session {
    Window wrapper;
    Window engine;
    QcomGeniSpi spi;
    UINT32 idValue;
};

UINT32 ioRead(VOID *context, UINT32 reg)
{
    return rd(*static_cast<const Window *>(context), reg);
}

VOID ioWrite(VOID *context, UINT32 reg, UINT32 value)
{
    wr(*static_cast<const Window *>(context), reg, value);
}

VOID ioDelay(VOID *, UINTN us)
{
    IODelay((UINT32)us);
}

/* Every wrap-0 QUP branch is voted through one shared register; when the branch is already running the
 * clock branch's CBCR clears once, so the vote only has to be written, not waited for. qcomGccVoteSet()
 * owns the read-modify-write, the readback and the "set-only" rule (QcomClk.h R2a): a driver physically
 * cannot clear a bit here, which matters because the same register is also the enable of the fuel
 * gauge, the backlight I2C engines and the Bluetooth UART (QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE). */
BOOL enableClocks(Session &)
{
    UINT32 readback = 0;
    const BOOL voted = qcomGccVoteSet(QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE, DAGU_TOUCH_GCC_VOTE, &readback);
    if (!voted) {
        LOG_ERROR(TAG_TOUCH, TOUCH_RT, "wrap0 vote 0x%08x did not land (readback 0x%08x)\n",
                  (UINT32)DAGU_TOUCH_GCC_VOTE, readback);
        return false;
    }
    LOG_DEBUG(TAG_TOUCH, TOUCH_RT, "wrap0 vote | 0x%08x -> 0x%08x\n", (UINT32)DAGU_TOUCH_GCC_VOTE, readback);
    return true;
}

BOOL preparePins(Session &)
{
    for (UINT32 index = 0; index < DAGU_TOUCH_SPI_GPIO_COUNT; index++) {
        /* Peripheral-muxed QUP4 pins: let the QUP engine own line direction (OE=0). */
        if (!configurePin(DAGU_TOUCH_SPI_TILE, DAGU_TOUCH_SPI_GPIO_FIRST + index, DAGU_TOUCH_QUP4_FUNC,
                          DAGU_TOUCH_PULL_NONE, DAGU_TOUCH_DRIVE_6MA, false)) {
            return false;
        }
    }
    /* The controller's attention line: a plain GPIO input with its pull-up enabled (the line is open-drain
     * active low; fdt.dts ts_active has bias-pull-up, so an undriven line must read high, not float). */
    if (!configurePin(DAGU_TOUCH_IRQ_TILE, DAGU_TOUCH_IRQ_GPIO, DAGU_TOUCH_GPIO_FUNC_GPIO, DAGU_TOUCH_PULL_UP,
                      DAGU_TOUCH_DRIVE_6MA, false)) {
        return false;
    }
    /* Reset stays an output at the level the boot loader chose (usually high): the controller keeps whatever
     * it was already running. The output latch is written before the output enable, so no low glitch is
     * driven. The level is read from the pad itself (IO bit 0), which is what the line actually sits at. */
    BOOL level = false;
    if (!qcomTlmmReadIn(DAGU_TOUCH_RST_TILE, DAGU_TOUCH_RST_GPIO, &level)) {
        LOG_ERROR(TAG_TOUCH, TOUCH_RT, "GPIO %u level unreadable\n", (UINT32)DAGU_TOUCH_RST_GPIO);
        return false;
    }
    if (!qcomTlmmSetOut(DAGU_TOUCH_RST_TILE, DAGU_TOUCH_RST_GPIO, level)) return false;
    if (!configurePin(DAGU_TOUCH_RST_TILE, DAGU_TOUCH_RST_GPIO, DAGU_TOUCH_GPIO_FUNC_GPIO, DAGU_TOUCH_PULL_UP,
                      DAGU_TOUCH_DRIVE_6MA, true)) {
        return false;
    }
    LOG_DEBUG(TAG_TOUCH, TOUCH_RT, "pins: qup4 on %u..%u, irq %u in, rst %u out (%s)\n", DAGU_TOUCH_SPI_GPIO_FIRST,
              DAGU_TOUCH_SPI_GPIO_FIRST + DAGU_TOUCH_SPI_GPIO_COUNT - 1, (UINT32)DAGU_TOUCH_IRQ_GPIO,
              (UINT32)DAGU_TOUCH_RST_GPIO, level ? "high" : "low");
    return true;
}

BOOL initEngine(Session &session)
{
    if (!mapWindow(session.wrapper, DAGU_TOUCH_QUP_BASE, DAGU_TOUCH_QUP_SIZE) ||
        !mapWindow(session.engine, DAGU_TOUCH_SE_BASE, DAGU_TOUCH_SE_SIZE)) {
        LOG_ERROR(TAG_TOUCH, TOUCH_RT, "QUP/SE windows missing\n");
        return false;
    }
    for (UINTN index = 0; index < sizeof session.spi; index++) reinterpret_cast<UINT8 *>(&session.spi)[index] = 0;
    /* The register pair and the poll delay are separate on purpose (QcomGeniSpi.h): the I/O pair stays two
     * functions so the SE core can take the same pair, and the delay is the engine's own. */
    session.spi.se = (QcomGeniIo){&session.engine, ioRead, ioWrite};
    session.spi.wrapper = (QcomGeniIo){&session.wrapper, ioRead, ioWrite};
    session.spi.delayUs = ioDelay;
    session.spi.delayCtx = nullptr;
    /* FIFO mode even when the engine reports its FIFO interface disabled (no GPI channel exists on this board),
     * and the engine's interrupt outputs left on (pollOnly = 2): the level is never routed to the GIC. */
    session.spi.allowFifoDisabled = 1;
    session.spi.pollOnly = 2;
    session.spi.pollLimit = 400000;

    INT32 result = qcom_geni_spi_init(&session.spi);
    if (result == 0) result = qcom_geni_spi_set_clock(&session.spi, DAGU_TOUCH_SPI_MAX_HZ, kSeRefClockHz, 0);
    if (result == 0) result = qcom_geni_spi_setup(&session.spi, (UINTN)QCOM_GENI_SPI_MODE_3, (UINTN)DAGU_TOUCH_SPI_CS);
    LOG_DEBUG(TAG_TOUCH, TOUCH_RT, "spi init proto=%u fifoDis=%u depth=%u width=%u rc=%d\n",
              session.spi.info.protocol, (UINT32)session.spi.info.fifoDisabled,
              (UINT32)session.spi.info.txFifoDepth, (UINT32)session.spi.info.fifoWidthBits,
              result);
    return result == 0;
}

/* One probe attempt; the controller's four ID bytes are kept for the init line either way. */
INT32 probe(Session &session)
{
    UINT8 id[4] = {0, 0, 0, 0};
    const INT32 result = hx83121_probe(&session.spi, id);
    session.idValue = (UINT32)id[0] | ((UINT32)id[1] << 8) | ((UINT32)id[2] << 16) | ((UINT32)id[3] << 24);
    return result;
}

/* Pulse the reset line because the controller did not answer: low, then high, then let it boot. */
VOID pulseReset(UINT32)
{
    /* The pad is already a driven output with its pull-up programmed (preparePins); only the latch moves. */
    if (!qcomTlmmSetOut(DAGU_TOUCH_RST_TILE, DAGU_TOUCH_RST_GPIO, false)) return;
    IOSleep(kResetLowMs);
    if (!qcomTlmmSetOut(DAGU_TOUCH_RST_TILE, DAGU_TOUCH_RST_GPIO, true)) return;
    IOSleep(kResetHighMs);
    LOG_DEBUG(TAG_TOUCH, TOUCH_RT, "controller reset pulsed (%u ms low, %u ms high)\n", kResetLowMs,
              kResetHighMs);
}

BOOL attention(VOID)
{
    /* The line is active low; qcomTlmmReadIn() is IO bit 0 (the pad level). */
    BOOL high = true;
    if (!qcomTlmmReadIn(DAGU_TOUCH_IRQ_TILE, DAGU_TOUCH_IRQ_GPIO, &high)) return false;
    return !high;
}

/* One event fetch with up to kReadRetries short retries (the vendor platform layer retries its SPI read a few
 * times before declaring a bus failure). */
INT32 readFrameWithRetry(Session &session, HxTouchFrame &frame)
{
    INT32 result = hx83121_read_frame(&session.spi, &frame);
    for (UINT32 attempt = 0u; result < 0 && attempt < kReadRetries; attempt++) {
        IODelay(kReadRetryDelayUs);
        result = hx83121_read_frame(&session.spi, &frame);
    }
    return result;
}

/* Lift every finger, reset the controller and re-probe until it answers. Never returns the thread: a failed
 * probe backs off (growing, capped) and retries, so a dead bus cannot spin a core or flood the log. */
VOID recover(Session &session, UINT32 &resets, UINT32 &failedRecoveries)
{
    (void)dagu_hid_touch_release_all();
    for (;;) {
        resets++;
        pulseReset(0);
        IOSleep(200u);
        const INT32 result = probe(session);
        if (result == 0) {
            if (failedRecoveries != 0u || resets <= kLoggedRecoveries || (resets % 10u) == 0u) {
                LOG_INFO(TAG_TOUCH, TOUCH_RT, "HX83121A re-probed after reset #%u id=%02x%02x%02x%02x\n", resets,
                         session.idValue & 0xffu, (session.idValue >> 8) & 0xffu,
                         (session.idValue >> 16) & 0xffu, (session.idValue >> 24) & 0xffu);
            }
            failedRecoveries = 0u;
            return;
        }
        failedRecoveries++;
        UINT32 backoff = kRecoverBackoffMs * failedRecoveries;
        if (backoff > kRecoverBackoffCapMs) backoff = kRecoverBackoffCapMs;
        if (failedRecoveries <= kLoggedRecoveries || (failedRecoveries % 10u) == 0u) {
            LOG_WARN(TAG_TOUCH, TOUCH_RT, "reset #%u re-probe failed rc=%d (consecutive=%u); backing off %u ms\n",
                     resets, result, failedRecoveries, backoff);
        }
        IOSleep(backoff);
    }
}

VOID poll(Session &session)
{
    UINT32 reads = 0;
    UINT32 frames = 0;
    UINT32 invalid = 0;
    UINT32 errors = 0;
    UINT32 resets = 0;
    UINT32 consecutiveErrors = 0;
    UINT32 consecutiveInvalid = 0;
    UINT32 failedRecoveries = 0;
    for (;;) {
        IOSleep(kPollMs);
        if (!attention()) continue;
        /* One assertion drains at most kMaxFramesPerWake frames; a line that stays low is bounded by that
         * cap and by the 2 ms poll floor above, so it can never starve the CPU. */
        for (UINT32 burst = 0u; burst < kMaxFramesPerWake; burst++) {
            HxTouchFrame frame = {};
            const INT32 result = readFrameWithRetry(session, frame);
            if (result < 0) {
                errors++;
                consecutiveErrors++;
                if (consecutiveErrors == 1u || (errors % 100u) == 0u) {
                    LOG_ERROR(TAG_TOUCH, TOUCH_RT, "read failed rc=%d errors=%u irq=%08x status=%08x\n", result,
                              errors, session.spi.snapIrq, session.spi.snapStatus);
                }
                /* After a few consecutive faults, lift what the event driver still believes is down. */
                if (consecutiveErrors >= kReleaseAfterFaults) (void)dagu_hid_touch_release_all();
                if (consecutiveErrors >= kMaxReadErrors) {
                    if (resets < kLoggedRecoveries || (resets % 10u) == 0u) {
                        LOG_ERROR(TAG_TOUCH, TOUCH_RT, "bus dead after %u consecutive errors; resetting\n",
                                  consecutiveErrors);
                    }
                    recover(session, resets, failedRecoveries);
                    consecutiveErrors = 0u;
                    consecutiveInvalid = 0u;
                }
                publishTouchCounters(frames, invalid, errors, resets);
                break;
            }
            consecutiveErrors = 0u;
            reads++;
            if (result == 0) {
                /* Checksum mismatch or an all-zero packet: the controller has not finished writing it. */
                invalid++;
                consecutiveInvalid++;
                if (consecutiveInvalid >= kReleaseAfterFaults) (void)dagu_hid_touch_release_all();
                if (consecutiveInvalid > kMaxInvalidFrames) {
                    if (resets < kLoggedRecoveries || (resets % 10u) == 0u) {
                        LOG_ERROR(TAG_TOUCH, TOUCH_RT, "%u consecutive invalid frames; resetting controller\n",
                                  consecutiveInvalid);
                    }
                    recover(session, resets, failedRecoveries);
                    consecutiveInvalid = 0u;
                }
                publishTouchCounters(frames, invalid, errors, resets);
                break;
            }
            consecutiveInvalid = 0u;
            frames++;
            if (frame.count > 0u) publishTouchActive();
            if (frame.overEdge != 0u) gTouchOverEdge += frame.overEdge;
            const INT32 sent = dagu_hid_touch_send(&frame);
            if (frames <= kLoggedFrames) {
                UINT32 x = 0, y = 0;
                for (UINT32 index = 0; index < HX83121_MAX_POINTS; index++) {
                    if (frame.points[index].down) {
                        x = frame.points[index].x;
                        y = frame.points[index].y;
                        break;
                    }
                }
                LOG_VERBOSE(TAG_TOUCH, TOUCH_HID, "frame #%u count=%u sel=%u first=(%u,%u) hid rc=%d reads=%u bad=%u\n",
                            frames, frame.count, frame.rawSel, x, y, sent, reads, invalid);
            }
            publishTouchCounters(frames, invalid, errors, resets);
            if (burst + 1u >= kMaxFramesPerWake || !attention()) break;
        }
    }
}

VOID run(VOID *, wait_result_t)
{
    Session *session = new Session();
    if (session == nullptr) {
        LOG_ERROR(TAG_TOUCH, TOUCH_RT, "no session (allocation failed)\n");
        return;
    }
    if (!enableClocks(*session) || !preparePins(*session)) return;
    if (!initEngine(*session)) return;
    initTouchActivityMonitor();

    INT32 result = probe(*session);
    if (result != 0) {
        LOG_WARN(TAG_TOUCH, TOUCH_RT, "no answer from the running controller (rc=%d id=%02x%02x%02x%02x); "
                                      "pulsing reset and retrying\n", result, session->idValue & 0xffu,
                 (session->idValue >> 8) & 0xffu, (session->idValue >> 16) & 0xffu,
                 (session->idValue >> 24) & 0xffu);
        pulseReset(0);
        result = probe(*session);
        if (result != 0) {
            LOG_ERROR(TAG_TOUCH, TOUCH_RT, "controller absent after reset (rc=%d id=%02x%02x%02x%02x)\n", result,
                      session->idValue & 0xffu, (session->idValue >> 8) & 0xffu,
                      (session->idValue >> 16) & 0xffu, (session->idValue >> 24) & 0xffu);
            return;
        }
    }
    LOG_INFO(TAG_TOUCH, TOUCH_RT, "HX83121A ready id=%02x%02x%02x%02x\n",
             session->idValue & 0xffu, (session->idValue >> 8) & 0xffu,
             (session->idValue >> 16) & 0xffu, (session->idValue >> 24) & 0xffu);
    LOG_DEBUG(TAG_TOUCH, TOUCH_RT, "resetting to run flash fw\n");
    /* Ensure the IC exits safe mode and reloads its 255 KiB NOR flash firmware cleanly. */
    pulseReset(0);
    IOSleep(200u);
    {
        BOOL high = true;
        if (qcomTlmmReadIn(DAGU_TOUCH_IRQ_TILE, DAGU_TOUCH_IRQ_GPIO, &high)) {
            LOG_DEBUG(TAG_TOUCH, TOUCH_RT, "polling every %u ms (irq=%u)\n", kPollMs, high ? 1u : 0u);
        }
    }
    poll(*session);
}

volatile bool gStarted;

}  // namespace

extern "C" BOOL dagu_touch_runtime_start(void)
{
    if (__atomic_load_n(&gStarted, __ATOMIC_ACQUIRE)) return true;
    /* Touch is TAG_TOUCH; this TU owns TOUCH_RT, the probe and the HID device set the rest. */
    DebugUtil::SetMasks(TAG_TOUCH, MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);
    DebugUtil::ApplyBootArgs(TAG_TOUCH, MASK_ALL);

    __atomic_store_n(&gStarted, true, __ATOMIC_RELEASE);
    thread_t worker = THREAD_NULL;
    const kern_return_t created = kernel_thread_start(run, nullptr, &worker);
    if (created != KERN_SUCCESS) {
        LOG_ERROR(TAG_TOUCH, TOUCH_RT, "kernel_thread_start failed rc=%d\n", (INT32)created);
        __atomic_store_n(&gStarted, false, __ATOMIC_RELEASE);
        return false;
    }
    thread_deallocate(worker);
    LOG_DEBUG(TAG_TOUCH, TOUCH_RT, "runtime thread started\n");
    return true;
}

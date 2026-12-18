// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sensors probe: the one entry point that brings package/Sensors up, `dagu-sensors=<mask>`.
//
// The hub, the lid/clamshell policy and the collectors own no boot-arg gate of their own: this
// file parses the mask once, opens the TAG_SENSOR log sub-bits, and then hands the actual polling to
// a single background thread. Same shape as package/Backlight/DaguBacklightProbe.cpp and
// package/Buttons/DaguButtonsRuntime.cpp, for the same reason: the board glue
// (package/core/Board/DaguBoardInit.cpp, L4 peripherals prio 60) calls this during boot init,
// and a probe that returns quickly is what keeps that path short.
//
// Hardware scope: this file only ever touches the two TLMM hall pads (qcom/hall/DaguHall.cpp), the
// HID sink (sink/DaguSensorHidSink.cpp, which publishes the motion persona plus the S1-A compass
// and temperature devices), and -- for the S2 AP-thermal bit -- the read-only TSENS0/TSENS1 windows
// (qcom/tsens/DaguTsens.cpp) and the shared-bus PMIC ADC5 conversions (qcom/adc/DaguAdc5.cpp). The
// battery stack -- BQ27Z561 fuel gauge, PM8150B/qpnp-smb5 charger mirror, IOPMPowerSource -- is
// package/Power/battery's, so the probe runs no I2C pass, no SPMI observer pass, no charger tick,
// and there is no weak edge into package/Power/charging any more.
//
// A second hardware door, and since S3-2 Wave 2 an asynchronous one: mask bit 0x400
// (qcom/slpi/DaguSlpiProbe.cpp) now starts the resident *live* stream -- FastRPC handshake, SUID
// discovery, a subscription per physical sensor, and every delivered sample converted into the
// hub's motion/compass/ALS channels. Nothing blocks: the start is one call from inside the loop at
// tick 600 (6.0 s in), which is safely after DaguAudioProbe (prio 70) has initialised AOSS QMP,
// and the hall/thermal work above never waits for it. The three one-shot rounds (boot observation,
// SEE probe, FastRPC) stay reachable from the console (`sensor.slpi run|dryrun|see|fastrpc`).
//
// One exception to "the thread does the work": the HID sink is staged by the probe itself, before
// the thread exists, because its OSKextLoadKextWithIdentifier + preModLoad/postModLoad pair has to
// stay serialized with every other staging pair of the boot -- running it from the poll thread is
// what let it overlap the display/GPU kext loads (sKextLock vs sStalledClassesLock, AB-BA). The poll
// thread therefore contains no kext load and no metaclass staging at all.
//
// Which channel comes up is decided by the sink, not here: DAGU_SENS_MOTION creates the three v12h
// motion devices, DAGU_SENS_COMPASS and DAGU_SENS_TEMP add their own, and ALS/Proximity/Barometer
// only produce one INFO line (no proven descriptor yet -- the sink never guesses one). The probe
// only answers "did the mask ask for any HID channel at all".
//
// D-019 gates this file is written against:
//   - "types.h" only: UINT8/UINT16/UINT32/INT32/UINTN/BOOL/CHAR8/VOID;
//   - DebugUtil v2 only: LOG_*(TAG_SENSOR, SENSOR_*, ...), never a direct console write;
//   - no non-trivial static constructors: the only file-scope objects with storage are
//     zero-initialised scalars and everything else is a constexpr constant, so this object
//     contributes nothing to __DATA,__mod_init_func and defines no __GLOBAL__sub_I_*
//     (scripts/dagu/macho_gate.py proves both);
//   - warning-clean under -Wall -Wextra -Werror -fno-exceptions -fno-rtti.
//
// Threading: exactly one poll thread per boot. `gProbeStarted` is the idempotence guard
// (compare-exchange, so a second probe call -- another entry point, a re-run of the boot arg --
// cannot start a second poller), and the thread is the only caller of the collectors: the hall poll
// is the hub's 10 ms heartbeat, the HID sink tick is 25 Hz and the two S2 thermal witnesses (TSENS +
// PMIC ADC5) run at 1 Hz, all driven from this one loop so they never race each other's state.
//
// Cost: one TLMM read pair every 10 ms (hall) and one already-built report pass every 40 ms (sink).
// Nothing here writes a pad ctl word; the only writes in this tree are the HID reports
// DaguSensorHidSink.cpp already owns.
#include "types.h"
#include "DaguSensorTypes.h"
#include "../qcom/slpi/DaguSlpiProbe.h"
#include "DaguSensorHub.h"
#include "../sink/DaguSensorHidSink.h"
#include "../qcom/hall/DaguHall.h"
#include "../qcom/hall/DaguLidClamshell.h"
#include "../qcom/tsens/DaguTsens.h"
#include "../qcom/adc/DaguAdc5.h"
#include "debug/DebugUtil.h"
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

/* 1 once a probe call has claimed the boot arg. Zero-initialised BSS: no constructor, and the CAS
 * below is the whole protocol -- the probe is called from one thread, but the guard is what makes a
 * second call a no-op rather than a second poll thread. */
static volatile UINT32 gProbeStarted = 0;

/* What dagu_sensor_hid_start() returned, decided by the probe before the poll thread is started and
 * read (never written) by it. Zero-initialised BSS like gProbeStarted: no constructor, so this object
 * adds nothing to __DATA,__mod_init_func and defines no __GLOBAL__sub_I_*. FALSE means either no HID
 * channel was asked for or the staging failed; both are equally non-fatal to the rest of the hub. */
static volatile BOOL gSinkOk = FALSE;

/* S3-2 Wave 2: the live stream's starter. qcom/slpi/DaguSlpiProbe.h declares it plainly for the
 * engine's own TU; here it is a weak import so a build that never links DaguSlpiProbe.cpp still
 * boots (the call below is skipped, exactly like the hub's `dagu_slpi_emit_status` edge). The symbol
 * resolves to this archive's own strong definition whenever the engine is in the image. */
extern "C" INT32 dagu_slpi_live_start(VOID) __attribute__((weak_import));

/* ---- poll thread ---------------------------------------------------------- */

static constexpr UINT32 kTickMs = 40u;
/* The HID sink is serviced at 25 Hz (one 40 ms tick), matching the reference gts7xlwifi cadence
 * and v12h's motion stream. Hall polling rides the same 25 Hz heartbeat (120 ms 3-sample debounce
 * for the magnetic folio cover) instead of waking 100 times/s to scan TLMM. */
static constexpr UINT32 kSinkTicks = 1u;
/* The S2 AP-thermal witnesses (TSENS + ADC5) are sampled at 1 Hz: 25 ticks of 40 ms. Their
 * conversions are seconds-scale on the silicon, so a faster loop only re-reads the same numbers,
 * and `tick == 0` is included so a boot log carries one temperature before the first second. */
static constexpr UINT32 kThermalTicks = 25u;
/* S3-2 Wave 2: 150 ticks * 40 ms = 6.0 s into this thread's life, which is comfortably after the
 * prio-70 DaguAudioProbe has initialised AOSS QMP -- the mailbox the SLPI's FastRPC handshake and
 * its S3-0 boot underneath both need. Starting the sensor DSP before that races the audio probe
 * for the QMP channel; starting it here means the first six seconds of this loop (hall, HID,
 * thermal) do not wait for a single SLPI register. */
static constexpr UINT32 kLiveStartTicks = 150u;
static constexpr UINT32 kLiveRetryTicks = 25u;
static constexpr UINT32 kLiveRetryMax = 10u;

static VOID daguSensorThread(VOID *arg, wait_result_t waitResult)
{
    (VOID)waitResult;
    /* The mask travels as the thread's cookie: one UINT32, already validated by the probe. */
    const UINT32 mask = (UINT32)(UINTPTR)arg;

    /* The hall collector installs itself only when its bit is set, and a false result is not fatal:
     * one unmapped pad still leaves the rest of the hub running. The lid policy is the hall
     * module's consumer, so it comes up exactly when the pads did. */
    const BOOL hallOk = ((mask & DAGU_SENS_HALL) != 0u) && dagu_hall_init();
    if (hallOk) {
        dagu_lid_clamshell_init();
    }
    /* The HID sink is the only IOKit class here, and it is the one piece this thread must not
     * stage: DaguSensorHidSink.cpp loads IOHIDFamily + IOHIDEventDriver and calls
     * OSMetaClass::preModLoad()/postModLoad(), i.e. exactly the lock order that must never overlap
     * an OSKextLoadKextWithIdentifier(). The probe staged it synchronously before this thread
     * existed (same serialized sequence as the KeyStore/Display/Touch probes) and the answer
     * travelled in through gSinkOk -- read-only here, and as non-fatal as an unmapped pad when it
     * is FALSE. */
    const BOOL sinkOk = __atomic_load_n(&gSinkOk, __ATOMIC_ACQUIRE);

    /* The two S2 AP-thermal witnesses are independent observers: TSENS is the read-only SoC
     * window pair, ADC5 the shared-SPMI PMIC conversions. Each gets its own bring-up answer and
     * neither can fail, delay or disable the other, the hall pads or the HID sink. The bit is
     * spelled in UINT32 because DAGU_SENS_AP_THERMAL lives in the S1-A enum and an enum|enum is a
     * -Wdeprecated warning. */
    const BOOL thermalAsked = ((mask & (UINT32)DAGU_SENS_AP_THERMAL) != 0u) ? TRUE : FALSE;
    const BOOL tsensOk = thermalAsked && dagu_tsens_init();
    const BOOL adcOk = thermalAsked && dagu_adc5_init();

    /* S3-2 Wave 2: the SLPI door is no longer a blocking round. It used to run the whole S3-0
     * observation here -- up to ~12 s of UFS image read, PAS/SMC, SMP2P, GLINK and QRTR -- before
     * this thread's first hall poll, which put the SLPI's bring-up in front of the 10 ms heartbeat
     * and in front of a mailbox DaguAudioProbe (prio 70) is still initialising. The resident live
     * stream replaces it: the mask bit only records that the boot asked for it, and the actual
     * dagu_slpi_live_start() happens 6.0 s into the loop (kLiveStartTicks), asynchronously, on the
     * engine's own thread. This thread never waits for the SLPI again.
     *
     * `slpiLinked` is the weak-import answer: a build that never linked qcom/slpi still boots, and
     * the tick-600 line then reads rc=-19 (DaguSlpiNoKernel) instead of failing to link. */
    const BOOL slpiAsked = ((mask & (UINT32)DAGU_SENS_SLPI) != 0u) ? TRUE : FALSE;
    const BOOL slpiLinked = (dagu_slpi_live_start != nullptr) ? TRUE : FALSE;

    LOG_INFO(TAG_SENSOR, SENSOR_HUB,
             "probe started mask=0x%x hall=%u sink=%u tsens=%u adc=%u slpi=%u/%u\n", (UINT32)mask,
             (UINT32)hallOk, (UINT32)sinkOk, (UINT32)tsensOk, (UINT32)adcOk, (UINT32)slpiAsked,
             (UINT32)slpiLinked);

    /* Nothing came up: do not hold a kernel thread for the whole boot, and do not let
     * `sensor.status` claim samples that will never arrive. A boot whose only bit was 0x400 is
     * the one exception: the live stream still has to be started (tick 600 below), so the thread
     * stays -- the loop body is then empty apart from the sleep and that one start (hall, sink,
     * tsens and adc are all off), which is the honest shape of "the SLPI was the only thing asked
     * for". */
    if (!hallOk && !sinkOk && !tsensOk && !adcOk && !slpiAsked) {
        return;
    }

    /* The live stream is started exactly once, from inside the loop (kLiveStartTicks), never from
     * a laxity/thread-start path: it owns its own kernel thread and this thread only hands it the
     * request. */
    BOOL slpiStarted = FALSE;
    UINT32 slpiRetries = 0u;

    for (UINT32 tick = 0;; tick++) {
        /* The hall poll is the heartbeat: it runs every tick, so the hub's pollCount keeps moving
         * even when neither magnet changes, which is what makes a stalled collector visible in
         * `sensor.status`. The hub republishes sensor.hall.lid / tablet only on an edge. */
        if (hallOk) {
            DaguHallSample hall{};
            if (dagu_hall_poll(&hall)) {
                dagu_sensor_hub_update_hall(&hall);
                dagu_lid_clamshell_update(&hall);
            }
        }

        /* The sink feeds its owned HID devices every fourth tick. Motion re-states the gravity
         * vector, compass/temperature emit on a hub update or on their own (200 ms / 1000 ms)
         * heartbeat, all counted inside the sink in these 40 ms units. The motion counters go into
         * HWMonitor's DETAIL nodes on the same cadence; the hub itself skips the publish while
         * DETAIL is masked off. */
        if (sinkOk && ((tick % kSinkTicks) == 0u)) {
            dagu_sensor_hid_tick();

            DaguMotionStatus motion{};
            if ((dagu_sensor_motion_get_status != nullptr) &&
                dagu_sensor_motion_get_status(&motion)) {
                dagu_sensor_hub_update_motion(&motion);
            }
        }

        /* The S2 thermal witnesses run at 1 Hz (tick 0 included). A collector whose init failed
         * is simply never polled; the one that came up keeps sampling, and both remain read-only
         * with respect to the hardware (TSENS is a witness, ADC5 owns only its own conversions). */
        if ((tsensOk || adcOk) && ((tick % kThermalTicks) == 0u)) {
            if (tsensOk) {
                dagu_tsens_poll();
            }
            if (adcOk) {
                dagu_adc5_poll();
            }
        }

        /* S3-2 Wave 2: 6.0 s in, ask the resident SLPI live stream to start. One call, once: the
         * engine runs on its own kernel thread from here on (FastRPC handshake -> SUID sweep ->
         * subscriptions -> streaming), and while it runs every delivered sample lands in the hub's
         * motion/compass/ALS channels through the update_*_hw() doors. The rc is logged once, at
         * INFO, because it is the answer to "did the boot's 0x400 bit actually buy anything?" --
         * 0 = started, -2 = an SLPI round already held the latch, -19 = this build has no live
         * engine, anything else = the thread could not be created or the engine refused. */
        if (slpiAsked && !slpiStarted && (tick >= kLiveStartTicks) &&
            (((tick - kLiveStartTicks) % kLiveRetryTicks) == 0u)) {
            const INT32 lrc = (dagu_slpi_live_start != nullptr) ? dagu_slpi_live_start()
                                                               : DaguSlpiNoKernel;
            if (lrc == DaguSlpiBusy && slpiRetries < kLiveRetryMax) {
                slpiRetries++;
                LOG_WARN(TAG_SENSOR, SENSOR_SLPI,
                         "live stream busy at boot (attempt %u/%u), retrying in 1s\n",
                         (UINT32)slpiRetries, (UINT32)kLiveRetryMax);
            } else {
                slpiStarted = TRUE;
                LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "live stream start rc=%d\n", (INT32)lrc);
            }
        }

        IOSleep(kTickMs);
    }
}

/* ---- probe entry point ---------------------------------------------------- */

extern "C" VOID dagu_sensors_probe(VOID)
{
    /* `dagu-sensors=<mask>`: 1 hall, 8 motion, 0x20 compass, 0x40 temperature (DaguSensorTypes.h).
     * Bits 1 and 2 are the retired fuel/PMIC selects and are ignored -- the committed
     * `dagu-sensors=15` therefore still brings up every collector this tree has, and the sink still
     * publishes exactly the three v12h motion devices for it. Absent or zero means the sensors are
     * not part of this boot; nothing below runs, and the archive stays inert even though the board
     * glue force-loads it. */
    UINT32 mask = 0;
    if (!PE_parse_boot_argn("dagu-sensors", &mask, sizeof(mask))) {
        return;
    }
    if (mask == 0u) {
        return;
    }
    /* Claim the call before doing anything observable: a second probe must return here, and a failed
     * thread start releases the claim so a later call may retry. */
    if (__atomic_exchange_n(&gProbeStarted, 1u, __ATOMIC_ACQ_REL) != 0u) {
        return;
    }

    /* Default log mask for this module: the five sub-bits the sensors print (hub/hall/motion/temp/
     * slpi) get I/W/E, read back and OR-ed so no earlier module's mask is dropped.
     * `dagu-log-sensor-{v,d,i,w,e}` overrides; the 25 Hz motion stream is VERBOSE, so it stays quiet
     * unless asked for.
     *
     * S3-2 Wave 2 added SENSOR_SLPI to this list: the live stream's only boot-visible output is a
     * handful of INFO lines (engine serving, SUIDs answered, "streaming N sensor(s)", stopped), and
     * a mask that kept the sub-bit closed would make a working stream and a missing one look
     * identical from the console. The 10 Hz sample dump is VERBOSE inside DaguSlpiProbe.cpp, so this
     * does not turn the stream into console spam. */
    {
        const UINT64 ownSubs = DEBUGUTIL_SUB_BIT(SENSOR_HUB) | DEBUGUTIL_SUB_BIT(SENSOR_HALL) |
                               DEBUGUTIL_SUB_BIT(SENSOR_MOTION) | DEBUGUTIL_SUB_BIT(SENSOR_TEMP) |
                               DEBUGUTIL_SUB_BIT(SENSOR_SLPI);
        constexpr UINT32 levels = MASK_I | MASK_W | MASK_E;
        for (UINT32 lvl = LVL_V; lvl < LVL_COUNT; lvl++) {
            if ((levels & (1u << lvl)) == 0u) continue;
            const LevelIdx level = static_cast<LevelIdx>(lvl);
            DebugUtil::SetMask(TAG_SENSOR, level, DebugUtil::GetMask(TAG_SENSOR, level) | ownSubs);
        }
        DebugUtil::ApplyBootArgs(TAG_SENSOR, MASK_ALL);
    }

    /* The hub records the requested mask, opens its own sub-bit and registers the HWMonitor value
     * slots. It owns no hardware and no thread, so it comes up before anything can push a sample at
     * it. */
    dagu_sensor_hub_init(mask);

    /* The HID sink is staged here, on this thread, and *before* the poll thread exists: it is the
     * only code path that calls OSKextLoadKextWithIdentifier + OSMetaClass::preModLoad()/postModLoad(),
     * and doing that from a background thread is what let it race the display/GPU kext loads
     * (sKextLock vs sStalledClassesLock, AB-BA). This call site sits just below dagu_touch_probe(),
     * which has already loaded IOHIDFamily, and inside the same display-late-probe sequence that
     * runs every other staging pair, so those loads are strictly ordered. The answer goes to the
     * thread through gSinkOk; the thread only reads it.
     *
     * The sink decides per channel: only DAGU_SENS_MOTION / COMPASS / TEMP create a device, and the
     * ALS/PROX/BARO bits merely produce the "channel deferred" INFO line. */
    /* The two mask groups live in two separate enums (the legacy pair and the S1-A bits), so the
     * combination is spelled in UINT32 on purpose: an enum|enum here is a -Wdeprecated warning. */
    const UINT32 hidMask = mask & ((UINT32)DAGU_SENS_MOTION | (UINT32)DAGU_SENS_COMPASS |
                                   (UINT32)DAGU_SENS_TEMP | (UINT32)DAGU_SENS_ALS |
                                   (UINT32)DAGU_SENS_PROX | (UINT32)DAGU_SENS_BARO);
    if (hidMask != 0u) {
        __atomic_store_n(&gSinkOk, dagu_sensor_hid_start(mask) ? TRUE : FALSE, __ATOMIC_RELEASE);
    }

    /* One background thread for both collectors: the hall pads are polled on it and the HID sink
     * service rides the same loop, so the two never race each other's state. */
    thread_t worker = THREAD_NULL;
    const kern_return_t created = kernel_thread_start(daguSensorThread, (VOID *)(UINTPTR)mask,
                                                      &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gProbeStarted, 0u, __ATOMIC_RELEASE);
        LOG_ERROR(TAG_SENSOR, SENSOR_HUB, "kernel_thread_start failed rc=%d\n", (INT32)created);
        return;
    }
    thread_deallocate(worker);
    LOG_DEBUG(TAG_SENSOR, SENSOR_HUB, "poll thread started mask=0x%x\n", (UINT32)mask);
}

// SPDX-License-Identifier: BSD-2-Clause-Patent
// S2-B PMIC thermals of dagu (Xiaomi Pad 6, SM8250-AC): the PM8150/8150B/8150L ADC5 collector.
//
// What it does, once per poll: for every channel in DaguAdc5Core.h's table whose PMIC resolved to
// an EE-0-owned APID, run one complete ADC5 conversion under the driver's TAS lock, decode the
// code, fold the round into the summary, republish the five DETAIL HWMonitor slots and log the
// round at VERBOSE. The fifth slot, sensor.adc.wifi, is the PM8150L 0x4D channel DAGU_ADC5_ROLE_WIFI
// -- the device tree's `wifi_therm` zone; it was already polled, the role only publishes it.
//
// What it must never do: write a register on a PMIC whose PPID did not resolve or whose ownership
// word is not EE 0 (the arbiter's write gate would refuse, and probing anyway is how a foreign EE's
// peripheral gets corrupted); poll for EOC without a bound; publish code 0x8000 or a value outside
// the plausibility window. The only register writes in this file are the five config bytes, the
// start command, and nothing else -- every other access is a byte read.
//
// Concurrency: one poll thread is the writer of gSummary; a console reader goes through
// dagu_adc5_get_summary()'s seqlock. The conversion lock is a DaguMmioLock (the tree's one-byte
// test-and-set lock) held across the five-register cycle, because the ADC5 peripheral has no
// "convert channel N" atomic: a second writer between our config write and our data read would
// return its channel's voltage under our channel's name.
//
// D-019 gates this file is written against:
//   - "types.h" only for the width types; DebugUtil v2 only for logging (never a bare console
//     write), so the SENSOR_TEMP sub-tag is what `dagu-log-sensor-*` filters on;
//   - no IOKit include: the SPMI bus and the mmio lock are the core/soc layers' job, and this
//     collector has no class, no thread and no timer;
//   - no non-trivial static constructors: gPmic/gSummary/gConvertLock and the handles are POD in
//     __BSS, so this object adds nothing to __mod_init_func;
//   - warning-clean under -Wall -Wextra -Werror -fno-exceptions -fno-rtti.

#include "DaguAdc5.h"
#include "DaguAdc5Core.h"
#include "types.h"
#include "debug/DebugUtil.h"
#include "mmio/DaguMmio.h"
#include "hwmonitor/HWMonitor.h"
#include "soc/Qcom/spmi/DaguSpmiV5.h"

// The kernel's own microsecond delay (libkern export, same declaration DaguEpss.cpp uses). It is
// the only delay this file needs: the EOC poll is 100 reads of a PMIC register, and the pause
// between two of them is what keeps a hung conversion from spinning the CPU flat for 20 ms.
extern "C" {
VOID IODelay(UINT32 microseconds);
}

namespace {

/* ---- bring-up state ------------------------------------------------------ */

constexpr UINT32 kStateCold = 0u;     /* nothing resolved yet (or a retryable failure) */
constexpr UINT32 kStateBusy = 1u;     /* one thread owns the bring-up */
constexpr UINT32 kStateReady = 2u;    /* the shared bus is up and at least one PMIC is usable */
constexpr UINT32 kStateUnusable = 3u; /* bus up, but every PPID was unmapped or foreign-owned */

/* bringUp()'s three answers, mapped onto the state machine by dagu_adc5_init(). */
constexpr UINT32 kBringUpRetry = 0u;    /* the shared bus is not up yet: legal to try again */
constexpr UINT32 kBringUpUnusable = 1u; /* no PMIC can be read: park for the boot */
constexpr UINT32 kBringUpReady = 2u;

/* How many failures of one kind before the bench is told (and again every kRewarnFails after).
 * At the 1 Hz poll cadence the first line is immediate and the next one is ten minutes later,
 * which is what a dead PMIC deserves. */
constexpr UINT32 kRewarnFails = 600u;

/* HWMonitor node paths. All five are DETAIL, so a default `hwmon.read` stays as quiet as before
 * this collector existed; `hwmon.mask sensor 3` opens them. */
const CHAR8 kGroupSensor[] = "sensor";
const CHAR8 kUnitMilliC[] = "mC";
const CHAR8 kNodeSkin[] = "sensor.adc.skin";
const CHAR8 kNodeQuiet[] = "sensor.adc.quiet";
const CHAR8 kNodePmicDie[] = "sensor.adc.pmic_die";
const CHAR8 kNodeChgTemp[] = "sensor.adc.chg_temp";
const CHAR8 kNodeWifi[] = "sensor.adc.wifi";

/* One PMIC's ADC5 answer. `usable` is the only field a poll may branch on: it is TRUE only when
 * the PPID resolved AND the ownership word says EE 0, i.e. when both a read and a write are legal. */
struct Adc5Pmic {
    UINT32 index; /* DAGU_ADC5_PMIC_* */
    UINT32 ppid;
    UINT32 apid;
    UINT32 ownerEe;
    BOOL usable;
};

/* The bench name of a PMIC, out of the index resolved at bring-up. */
const CHAR8 *pmicLabel(const Adc5Pmic *pmic)
{
    return dagu_adc5_pmic_name((pmic != NULL) ? pmic->index : DAGU_ADC5_PMIC_COUNT);
}

Adc5Pmic gPmic[DAGU_ADC5_PMIC_COUNT];

volatile UINT32 gState = kStateCold;

/* The one conversion lock. File scope, zero-initialised: no constructor, no boot-order dependency. */
DaguMmioLock gConvertLock = DAGU_MMIO_LOCK_INIT;

/* The last summary plus its seqlock (odd = being written). Only the poll thread stores here. */
DaguAdc5Summary gSummary;
volatile UINT32 gSummarySeq = 0u;

HwMonHandle gSkinNode = HW_MON_INVALID_HANDLE;
HwMonHandle gQuietNode = HW_MON_INVALID_HANDLE;
HwMonHandle gPmicDieNode = HW_MON_INVALID_HANDLE;
HwMonHandle gChgTempNode = HW_MON_INVALID_HANDLE;
HwMonHandle gWifiNode = HW_MON_INVALID_HANDLE;

/* Bench counters, not policy: they only decide when a WARN is worth a line. */
UINT32 gReadFails = 0u;
UINT32 gWriteFails = 0u;
UINT32 gStartFails = 0u;
UINT32 gTimeoutFails = 0u;
UINT32 gErrorCodes = 0u;
UINT32 gLastStatus = 0u;
BOOL gFirstValidLogged = FALSE;

/* ---- logging and registration helpers ------------------------------------ */

/* Opens the SENSOR_TEMP sub-tag at INFO/WARN/ERROR (the same bit DaguTsens.cpp opens). DebugUtil::
 * ApplyBootArgs() then lets `dagu-log-sensor-*` override it, and OR-ing the bit keeps the other
 * SENSOR_* sub-tags the hub enabled untouched. */
VOID enableLogMask(VOID)
{
    const UINT64 tempBit = DEBUGUTIL_SUB_BIT(SENSOR_TEMP);
    DebugUtil::SetMask(TAG_SENSOR, LVL_I, DebugUtil::GetMask(TAG_SENSOR, LVL_I) | tempBit);
    DebugUtil::SetMask(TAG_SENSOR, LVL_W, DebugUtil::GetMask(TAG_SENSOR, LVL_W) | tempBit);
    DebugUtil::SetMask(TAG_SENSOR, LVL_E, DebugUtil::GetMask(TAG_SENSOR, LVL_E) | tempBit);
    DebugUtil::ApplyBootArgs(TAG_SENSOR, MASK_ALL);
}

/* Registers one DETAIL I64 slot. A failure (registry full, path too long) is reported once by the
 * caller and never takes the collector down: monitoring is not a dependency of sampling. */
HwMonHandle registerNode(const CHAR8 *path)
{
    HwMonValueDesc desc{};
    desc.path = path;
    desc.group = kGroupSensor;
    desc.unit = kUnitMilliC;
    desc.kind = HW_MON_I64;
    desc.level = HW_MON_LVL_DETAIL;
    desc.perms = HW_MON_PERM_R;
    return hw_mon_register_value(&desc);
}

/* Publishes one role when this round produced it. An invalid handle is a no-op (the node was not
 * registered) and a masked-off slot is a no-op inside the registry. */
VOID publishNode(HwMonHandle handle, BOOL has, INT32 milliC)
{
    if ((has == FALSE) || (handle == HW_MON_INVALID_HANDLE)) {
        return;
    }
    (VOID)hw_mon_publish_i64(handle, (INT64)milliC);
}

/* One WARN on the first failure of a kind and one every kRewarnFails after. `count` has already
 * been incremented by the caller. */
VOID warnThrottled(UINT32 count, const CHAR8 *what, const CHAR8 *pmicName, UINT8 channel)
{
    if ((count == 1u) || ((count % kRewarnFails) == 0u)) {
        LOG_WARN(TAG_SENSOR, SENSOR_TEMP, "adc5 %s ch 0x%02x: %s (%u times)\n", pmicName,
                 (unsigned)channel, what, (unsigned)count);
    }
}

/* ---- one conversion ------------------------------------------------------ */

/* The whole hardware cycle for one channel, under gConvertLock:
 *
 *   read 0x42..0x46  ->  cfg[2] = channel, cfg[4] |= 0x80  ->  write the five bytes back
 *   ->  write 0x47 = 0x80  ->  poll 0x08 until (status & 0x03) == 0x01
 *   ->  read 0x50/0x51  ->  code = d0 | (d1 << 8)
 *
 * Every byte goes through daguSpmiV5ReadByte()/WriteByte(), which take the shared bus's own
 * transaction lock underneath; this lock is the coarser one the ADC5 peripheral needs. The
 * write is passed pmic->ownerEe, so the arbiter's EE-0 gate stays in force even here.
 *
 * FALSE on any bus error, on a start that never produced EOC, or on a data read that failed;
 * *code is only written on success. */
BOOL convertChannel(const Adc5Pmic *pmic, UINT8 channel, UINT16 *code)
{
    DaguSpmiV5Bus *bus = daguSpmiV5SharedBus();
    UINT8 config[DAGU_ADC5_CONFIG_BYTES];
    BOOL ok = FALSE;

    if ((bus == NULL) || (pmic == NULL) || (code == NULL) || (pmic->usable == FALSE)) {
        return FALSE;
    }

    for (UINT32 index = 0u; index < DAGU_ADC5_CONFIG_BYTES; ++index) {
        config[index] = 0u;
    }

    daguMmioLockAcquire(&gConvertLock);
    for (;;) {
        /* 1. Read the block first: everything except the channel and the enable bit is preserved
         *    byte for byte, which is why no config word is synthesised here. */
        BOOL stepOk = TRUE;
        for (UINT32 index = 0u; index < DAGU_ADC5_CONFIG_BYTES; ++index) {
            if (daguSpmiV5ReadByte(bus, pmic->apid, DAGU_ADC5_REG_CONFIG + index,
                                   &config[index]) == FALSE) {
                stepOk = FALSE;
                break;
            }
        }
        if (stepOk == FALSE) {
            ++gReadFails;
            warnThrottled(gReadFails, "config read failed", pmicLabel(pmic), channel);
            break;
        }

        /* 2. Arm the channel and write the block back. */
        dagu_adc5_arm_config(config, channel);
        for (UINT32 index = 0u; index < DAGU_ADC5_CONFIG_BYTES; ++index) {
            if (daguSpmiV5WriteByte(bus, pmic->apid, pmic->ownerEe,
                                    DAGU_ADC5_REG_CONFIG + index, config[index]) == FALSE) {
                stepOk = FALSE;
                break;
            }
        }
        if (stepOk == FALSE) {
            ++gWriteFails;
            warnThrottled(gWriteFails, "config write failed", pmicLabel(pmic), channel);
            break;
        }

        /* 3. Start the conversion. */
        if (daguSpmiV5WriteByte(bus, pmic->apid, pmic->ownerEe, DAGU_ADC5_REG_START,
                                DAGU_ADC5_START_CMD) == FALSE) {
            ++gStartFails;
            warnThrottled(gStartFails, "start write failed", pmicLabel(pmic), channel);
            break;
        }

        /* 4. Bounded EOC poll. A read failure inside the poll is a failed conversion, not a
         *    reason to keep polling; the last status word is kept for the WARN line. */
        BOOL eoc = FALSE;
        BOOL pollOk = TRUE;
        for (UINT32 tries = 0u; tries < DAGU_ADC5_EOC_TRIES; ++tries) {
            UINT8 status = 0u;
            if (daguSpmiV5ReadByte(bus, pmic->apid, DAGU_ADC5_REG_STATUS, &status) == FALSE) {
                pollOk = FALSE;
                break;
            }
            gLastStatus = (UINT32)status;
            if (dagu_adc5_status_eoc(gLastStatus) != FALSE) {
                eoc = TRUE;
                break;
            }
            if ((tries + 1u) < DAGU_ADC5_EOC_TRIES) {
                IODelay(DAGU_ADC5_EOC_DELAY_US);
            }
        }
        if ((pollOk == FALSE) || (eoc == FALSE)) {
            ++gTimeoutFails;
            warnThrottled(gTimeoutFails, "no EOC", pmicLabel(pmic), channel);
            break;
        }

        /* 5. Take the two data bytes. */
        UINT8 data0 = 0u;
        UINT8 data1 = 0u;
        if ((daguSpmiV5ReadByte(bus, pmic->apid, DAGU_ADC5_REG_DATA0, &data0) == FALSE) ||
            (daguSpmiV5ReadByte(bus, pmic->apid, DAGU_ADC5_REG_DATA1, &data1) == FALSE)) {
            ++gReadFails;
            warnThrottled(gReadFails, "data read failed", pmicLabel(pmic), channel);
            break;
        }

        *code = dagu_adc5_join_code(data0, data1);
        ok = TRUE;
        break;
    }
    daguMmioLockRelease(&gConvertLock);
    return ok;
}

/* ---- summary seqlock ----------------------------------------------------- */

/* Written only by the poll thread. The store to 1 is the "torn, do not read" marker; the release
 * store of 0 publishes the finished struct. */
VOID summaryWriteBegin(VOID)
{
    __atomic_store_n(&gSummarySeq, 1u, __ATOMIC_RELAXED);
}

VOID summaryWriteEnd(VOID)
{
    __atomic_store_n(&gSummarySeq, 0u, __ATOMIC_RELEASE);
}

/* ---- bring-up ------------------------------------------------------------ */

/* Resolves the three PPIDs, marks a PMIC usable only when it is mapped AND owned by EE 0, then
 * registers the five slots. Returns one of the kBringUp* values: the caller owns gState. */
UINT32 bringUp(VOID)
{
    enableLogMask();

    /* The shared bus is the reason this module has no mapping code of its own: it is the one
     * mapping of core/chnls/obsrvr/cnfg plus the one PPID->APID search the whole PMIC stack uses. */
    if (daguSpmiV5SharedBus() == NULL) {
        LOG_ERROR(TAG_SENSOR, SENSOR_TEMP, "adc5: shared SPMI bus unavailable\n");
        return kBringUpRetry;
    }

    UINT32 usable = 0u;
    for (UINT32 index = 0u; index < DAGU_ADC5_PMIC_COUNT; ++index) {
        Adc5Pmic *pmic = &gPmic[index];
        pmic->index = index;
        pmic->ppid = dagu_adc5_pmic_ppid(index);
        pmic->apid = 0u;
        pmic->ownerEe = DAGU_SPMI_V5_OWNER_UNKNOWN;
        pmic->usable = FALSE;

        UINT32 apid = 0u;
        UINT32 ownerEe = DAGU_SPMI_V5_OWNER_UNKNOWN;
        const CHAR8 *name = dagu_adc5_pmic_name(index);

        if (daguSpmiV5SharedFindApid(pmic->ppid, &apid, &ownerEe) == FALSE) {
            LOG_INFO(TAG_SENSOR, SENSOR_TEMP, "adc5 %s ppid 0x%03x: no APID (unusable)\n", name,
                     (unsigned)pmic->ppid);
            continue;
        }

        pmic->apid = apid;
        pmic->ownerEe = ownerEe;
        if (ownerEe != DAGU_SPMI_V5_OWNER_AP) {
            /* The write gate would refuse the config write; more importantly, an ADC5 peripheral
             * owned by another EE is that EE's to configure, so this collector stays out of it. */
            LOG_WARN(TAG_SENSOR, SENSOR_TEMP,
                     "adc5 %s ppid 0x%03x -> apid %u owned by EE %u, not EE %u (unusable)\n", name,
                     (unsigned)pmic->ppid, (unsigned)apid, (unsigned)ownerEe,
                     (unsigned)DAGU_SPMI_V5_OWNER_AP);
            continue;
        }

        pmic->usable = TRUE;
        ++usable;
        LOG_INFO(TAG_SENSOR, SENSOR_TEMP, "adc5 %s ppid 0x%03x -> apid %u owner EE %u\n", name,
                 (unsigned)pmic->ppid, (unsigned)apid, (unsigned)ownerEe);
    }

    gSkinNode = registerNode(kNodeSkin);
    gQuietNode = registerNode(kNodeQuiet);
    gPmicDieNode = registerNode(kNodePmicDie);
    gChgTempNode = registerNode(kNodeChgTemp);
    gWifiNode = registerNode(kNodeWifi);
    if ((gSkinNode == HW_MON_INVALID_HANDLE) || (gQuietNode == HW_MON_INVALID_HANDLE) ||
        (gPmicDieNode == HW_MON_INVALID_HANDLE) || (gChgTempNode == HW_MON_INVALID_HANDLE) ||
        (gWifiNode == HW_MON_INVALID_HANDLE)) {
        LOG_WARN(TAG_SENSOR, SENSOR_TEMP, "HWMonitor slots unavailable (registry full?)\n");
    }

    if (usable == 0u) {
        LOG_WARN(TAG_SENSOR, SENSOR_TEMP,
                 "adc5: no PMIC ADC5 peripheral is usable; collector parked\n");
        return kBringUpUnusable;
    }

    LOG_INFO(TAG_SENSOR, SENSOR_TEMP, "adc5 %u/%u PMIC, %u thermal channels\n", (unsigned)usable,
             (unsigned)DAGU_ADC5_PMIC_COUNT, (unsigned)DAGU_ADC5_CHANNEL_COUNT);
    return kBringUpReady;
}

/* ---- public API ---------------------------------------------------------- */

} // namespace

BOOL dagu_adc5_init(VOID)
{
    const UINT32 state = __atomic_load_n(&gState, __ATOMIC_ACQUIRE);
    if (state == kStateReady) {
        return TRUE;
    }
    if (state == kStateUnusable) {
        return FALSE;
    }

    UINT32 expected = kStateCold;
    if (__atomic_compare_exchange_n(&gState, &expected, kStateBusy, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE) == FALSE) {
        /* Another thread owns the bring-up. Report "not ready" without touching the bus; the next
         * poll observes READY (or retries a failed resolution itself). */
        return FALSE;
    }

    const UINT32 result = bringUp();
    if (result == kBringUpRetry) {
        /* The SPMI bus may not be up yet (a probe that ran before the arbiter was mapped must not
         * poison the collector for the whole boot), so leave the state retryable. */
        __atomic_store_n(&gState, kStateCold, __ATOMIC_RELEASE);
        return FALSE;
    }
    if (result == kBringUpUnusable) {
        /* A resolved arbiter with no EE-0-owned ADC5 peripheral is a hardware state, not a race:
         * re-searching it every second would only repeat the same three lookups forever. */
        __atomic_store_n(&gState, kStateUnusable, __ATOMIC_RELEASE);
        return FALSE;
    }

    __atomic_store_n(&gState, kStateReady, __ATOMIC_RELEASE);
    return TRUE;
}

VOID dagu_adc5_poll(VOID)
{
    if (dagu_adc5_init() == FALSE) {
        return;
    }

    INT32 milliC[DAGU_ADC5_CHANNEL_COUNT];
    BOOL valid[DAGU_ADC5_CHANNEL_COUNT];
    for (UINT32 index = 0u; index < DAGU_ADC5_CHANNEL_COUNT; ++index) {
        milliC[index] = 0;
        valid[index] = FALSE;
    }

    for (UINT32 index = 0u; index < DAGU_ADC5_CHANNEL_COUNT; ++index) {
        const DaguAdc5ChannelDesc *desc = &gDaguAdc5Channels[index];
        const Adc5Pmic *pmic = &gPmic[desc->pmic];
        if (pmic->usable == FALSE) {
            continue;
        }

        UINT16 code = 0u;
        if (convertChannel(pmic, desc->reg, &code) == FALSE) {
            continue;
        }

        INT32 value = 0;
        if (dagu_adc5_decode(desc->kind, code, &value) == FALSE) {
            /* Code 0x8000: the peripheral answered "no reading". Reporting it as 0 uV would give
             * -273 C on a die channel, so it is counted and dropped. */
            ++gErrorCodes;
            warnThrottled(gErrorCodes, "conversion error code", dagu_adc5_pmic_name(desc->pmic),
                          desc->reg);
            continue;
        }

        milliC[index] = value;
        valid[index] = TRUE;
    }

    summaryWriteBegin();
    dagu_adc5_summarize(milliC, valid, &gSummary);
    summaryWriteEnd();

    LOG_VERBOSE(TAG_SENSOR, SENSOR_TEMP,
                "adc5 %u/%u valid skin=%d quiet=%d die=%d chg=%d wifi=%d (last st 0x%02x)\n",
                (unsigned)gSummary.validCount, (unsigned)DAGU_ADC5_CHANNEL_COUNT,
                (int)gSummary.skinMilliC, (int)gSummary.quietMilliC, (int)gSummary.dieMilliC,
                (int)gSummary.chgTempMilliC, (int)gSummary.wifiMilliC, (unsigned)gLastStatus);

    if (gSummary.valid == FALSE) {
        return;
    }

    publishNode(gSkinNode, gSummary.hasSkin, gSummary.skinMilliC);
    publishNode(gQuietNode, gSummary.hasQuiet, gSummary.quietMilliC);
    publishNode(gPmicDieNode, gSummary.hasDie, gSummary.dieMilliC);
    publishNode(gChgTempNode, gSummary.hasChgTemp, gSummary.chgTempMilliC);
    publishNode(gWifiNode, gSummary.hasWifi, gSummary.wifiMilliC);

    if (gFirstValidLogged == FALSE) {
        gFirstValidLogged = TRUE;
        LOG_DEBUG(TAG_SENSOR, SENSOR_TEMP,
                  "first round: skin=%d quiet=%d die=%d chg=%d wifi=%d mC, %u/%u channels\n",
                  (int)gSummary.skinMilliC, (int)gSummary.quietMilliC, (int)gSummary.dieMilliC,
                  (int)gSummary.chgTempMilliC, (int)gSummary.wifiMilliC,
                  (unsigned)gSummary.validCount, (unsigned)DAGU_ADC5_CHANNEL_COUNT);
    }
}

BOOL dagu_adc5_get_summary(DaguAdc5Summary *out)
{
    if (out == NULL) {
        return FALSE;
    }

    for (UINT32 tries = 0u; tries < 8u; ++tries) {
        const UINT32 seq = __atomic_load_n(&gSummarySeq, __ATOMIC_ACQUIRE);
        if (seq != 0u) {
            daguMmioSpinHint();
            continue;
        }
        const DaguAdc5Summary copy = gSummary;
        if (__atomic_load_n(&gSummarySeq, __ATOMIC_ACQUIRE) != seq) {
            daguMmioSpinHint();
            continue;
        }
        *out = copy;
        return copy.valid;
    }

    /* No stable copy: hand back a zeroed summary (round 0) rather than a torn one. */
    dagu_adc5_summary_reset(out);
    return FALSE;
}

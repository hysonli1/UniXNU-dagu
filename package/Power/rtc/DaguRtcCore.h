/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PM8150 (SID 0) SPMI RTC: the pure half of package/Power/rtc.
 *
 * Everything here is register-offset arithmetic and time-range validation with no IOKit, no SPMI
 * poll loop and no device: it is compiled into the kernel driver and into
 * tests/rtc_host_tests.cpp unchanged, so the torn-read rule, the epoch clamp and the "who wins"
 * rule between the hardware counter and the learned offset are checked on the host instead of on a
 * board that boots to 1969 when they are wrong.
 *
 * Where the numbers come from (two independent sources, cross-checked):
 *
 *   1. this board's device tree, dagu.dtb (dtc -I dtb -O dts), inside /soc/qcom,spmi@c440000/
 *      .../qcom,pm8150_rtc:
 *          compatible = "qcom,pm8941-rtc";
 *          interrupts = <0x00 0x61 0x01 0x00>;   (SID 0, peripheral 0x6100: the alarm IRQ)
 *      i.e. the RTC block sits at PMIC address 0x6000 of SID 0, so its PPID is 0x060 and the alarm
 *      block (0x6100) is PPID 0x061. Both are already resolved by the arbiter map the charger,
 *      buttons and sensors readers walk (package/common/qcom/DaguSpmiV5.h).
 *   2. the vendor kernel this board ships, refs/dagu/Xiaomi_Kernel_OpenSource/drivers/rtc/
 *      rtc-pm8xxx.c:460-468 -- the `qcom,pm8941-rtc` row of that driver:
 *          .ctrl = 0x6046   .write = 0x6040   .read = 0x6048
 *      The upper byte is the peripheral (0x60), the lower byte the register inside it, so:
 *          RTC_CTRL     0x46   bit7 RTC_ENABLE (the counter runs from VCOIN, not from APSS)
 *          RTC_WRITE    0x40   4 bytes, EE1-owned on a phone (TZ/RPM) -- never written here
 *          RTC_READ     0x48   4 bytes little-endian seconds (RTC_READ_DATA0..3)
 *      and rtc-pm8xxx.c:64-68 documents the 32-bit counter as plain Unix seconds: the vendor's
 *      set_time() writes rtc_tm_to_time() into 0x40 and the hardware then counts on its own. That
 *      is why the counter is the primary wall-time source and an offset is only the fallback.
 *
 * THE TORN READ. 0x48 is one 32-bit latch-free counter, not a shadow pair: a read that straddles a
 * carry (e.g. 0x00FF_FFFF -> 0x0100_0000) can see the low byte from before and the high bytes from
 * after, which is off by up to 2^24 seconds. The vendor driver does not care (it reads once and
 * converts), a boot clock does: two reads whose difference is at most one second cannot straddle a
 * carry, so the second one is the consistent value. That is the whole rule, and it is why the
 * counter is read twice rather than 4 x 1 byte.
 *
 * THE RANGE. A PM8150 that lost VCOIN answers 0, and a wrong write answers something equally
 * arbitrary. Every candidate wall time is therefore clamped to [2020-01-01, 2100-01-01): wide enough
 * for this board's life, narrow enough that 1969-12-31 16:00 (the failure this module removes) and
 * the 2106 counter wrap are both refused rather than displayed.
 *
 * NO PMIC WRITE, EVER. This module only observes. RTC_CTRL/RTC_WRITE belong to the EE that runs
 * Android's time services, and the PM8150 SDAM at 0xb100 that the tree declares (dagu.dtb
 * sdam@b100, phandle 0x65a) is *not* an RTC offset cell: the fuel gauge owns it (nvmem-names
 * "fg_sdam"/"pbs_sdam" in the same DTB). The DTB has no nvmem-cells/offset pointer for the RTC, so
 * there is nothing verifiable to read there and this module reads nothing there -- it reports the
 * fact instead. The 32-bit offset-word helpers below exist for the shape a board with a declared
 * cell would need, and they are exercised on the host so a future board cannot bolt on an
 * unchecked SDAM read. */
#ifndef DAGU_RTC_CORE_H
#define DAGU_RTC_CORE_H

#include "types.h"

/* types.h defines BOOL but deliberately not TRUE/FALSE, because EDK2 and IOKit both bring their
 * own. A host test includes neither, so fill them in only when nothing else has -- the guards mean
 * the kernel build keeps osfmk/mach/boolean.h's definitions (same pattern as DaguSpmiV5.h). */
#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

/* ---- PM8150 RTC, SID 0 (see the header comment for both sources) ------------------------- */
#define DAGU_RTC_PPID              0x060U /* peripheral 0x6000: RTC_RW */
#define DAGU_RTC_ALARM_PPID        0x061U /* peripheral 0x6100: RTC_ALARM (never touched) */
#define DAGU_RTC_SDAM_PPID         0x0B1U /* peripheral 0xb100: PM8150 SDAM (fuel-gauge owned) */

#define DAGU_RTC_REG_CTRL          0x46U /* RTC_CTRL, bit 7 = RTC_ENABLE */
#define DAGU_RTC_CTRL_RUNNING      0x80U /* RTC_ENABLE: the counter is ticking */
#define DAGU_RTC_REG_READ0         0x48U /* RTC_READ_DATA0..3, 32-bit little-endian seconds */
#define DAGU_RTC_REG_WRITE0        0x40U /* RTC_WRITE, EE1-owned: defined for the record, never used */
#define DAGU_RTC_READ_BYTES        4U

/* How many counter reads one probe may take before the value is called unstable. Four is the
 * vendor driver's allowance too; a fifth read has never changed the answer on a healthy arbiter. */
#define DAGU_RTC_READ_TRIES        4U

/* The window every candidate wall time must land in: 2020-01-01 (1577836800) up to, not including,
 * 2100-01-01 (4102444800). See "THE RANGE" above. */
#define DAGU_RTC_EARLIEST          1577836800ULL
#define DAGU_RTC_LATEST            4102444800ULL

/* The 32-bit offset word an SDAM cell or a stored record would carry: 0 means "no offset recorded",
 * and the sum must still be inside the window. */
#define DAGU_RTC_OFFSET_WORD_MAX   0xFFFFFFFFULL

typedef enum DaguRtcStatus {
    DAGU_RTC_OK            = 0,
    DAGU_RTC_ERR_ARGUMENT  = -1, /* bad pointer: the caller's bug */
    DAGU_RTC_ERR_BUS       = -2, /* an observer read was refused/timed out */
    DAGU_RTC_ERR_UNSTABLE  = -3, /* every read pair straddled a carry: no consistent value */
    DAGU_RTC_ERR_STOPPED   = -4, /* RTC_CTRL bit 7 clear: the counter is not running */
    DAGU_RTC_ERR_RANGE     = -5, /* outside [DAGU_RTC_EARLIEST, DAGU_RTC_LATEST) */
    DAGU_RTC_ERR_EMPTY     = -6  /* the offset word is 0: nothing was recorded */
} DaguRtcStatus;

/* Where a resolved wall time came from, in the order the resolver tries them. `counter` is the
 * normal case on a board that has been in Android's hands (the PM8150 counts Unix seconds itself);
 * `offset` is what a running system's settime teaches us; `build_epoch` is the floor that makes a
 * dead coin cell show the kernel's build date instead of 1969. */
typedef enum DaguRtcSource {
    DAGU_RTC_SOURCE_NONE        = 0,
    DAGU_RTC_SOURCE_COUNTER     = 1,
    DAGU_RTC_SOURCE_OFFSET      = 2,
    DAGU_RTC_SOURCE_BUILD_EPOCH = 3
} DaguRtcSource;

/* One register read: `bytes` (1..4) little-endian bytes at `reg`, delivered as a word. The kernel
 * half implements it on the arbiter's observer channel; the host test on a fake register file. */
typedef BOOL (*DaguRtcReadWordFn)(VOID *context, UINT32 reg, UINT32 bytes, UINT32 *value);

static inline const CHAR8 *daguRtcSourceName(DaguRtcSource source)
{
    switch (source) {
    case DAGU_RTC_SOURCE_COUNTER:
        return "counter";
    case DAGU_RTC_SOURCE_OFFSET:
        return "offset";
    case DAGU_RTC_SOURCE_BUILD_EPOCH:
        return "build-epoch";
    case DAGU_RTC_SOURCE_NONE:
    default:
        return "none";
    }
}

/* Is this a wall time this board is allowed to display? */
static inline BOOL daguRtcRangeOk(UINT64 seconds)
{
    return ((seconds >= DAGU_RTC_EARLIEST) && (seconds < DAGU_RTC_LATEST)) ? TRUE : FALSE;
}

/* One 32-bit observer read of the RTC counter is already little-endian in RDATA0; this exists so the
 * host test's fake register file and the kernel path decode a byte array identically. */
static inline UINT32 daguRtcGet32Le(const UINT8 *raw)
{
    if (raw == NULL) {
        return 0U;
    }
    return (UINT32)raw[0] | ((UINT32)raw[1] << 8) | ((UINT32)raw[2] << 16) | ((UINT32)raw[3] << 24);
}

/* Did two consecutive counter reads stay inside one second? A larger step means the second read
 * landed after a carry (or the counter is not the one we think it is), so the pair is unusable. */
static inline BOOL daguRtcCounterStepOk(UINT32 previous, UINT32 next)
{
    return ((UINT32)(next - previous) <= 1U) ? TRUE : FALSE;
}

/* RTC_CTRL then the counter, twice, until two reads agree within one second.
 *
 * Order matters: RTC_ENABLE is checked first, because a stopped counter answers a perfectly stable
 * old value and "stable" is not "current". outCtrl may be NULL; outCounter and read may not. */
static inline DaguRtcStatus daguRtcReadCounterStable(DaguRtcReadWordFn read, VOID *context,
                                                     UINT8 *outCtrl, UINT32 *outCounter)
{
    UINT32 ctrl = 0U;
    UINT32 previous = 0U;
    UINT32 next = 0U;
    UINT32 attempt;

    if (outCtrl != NULL) {
        *outCtrl = 0U;
    }
    if (outCounter != NULL) {
        *outCounter = 0U;
    }
    if ((read == NULL) || (outCounter == NULL)) {
        return DAGU_RTC_ERR_ARGUMENT;
    }

    if (!read(context, (UINT32)DAGU_RTC_REG_CTRL, 1U, &ctrl)) {
        return DAGU_RTC_ERR_BUS;
    }
    if (outCtrl != NULL) {
        *outCtrl = (UINT8)(ctrl & 0xFFU);
    }
    if ((ctrl & DAGU_RTC_CTRL_RUNNING) == 0U) {
        return DAGU_RTC_ERR_STOPPED;
    }

    if (!read(context, (UINT32)DAGU_RTC_REG_READ0, (UINT32)DAGU_RTC_READ_BYTES, &previous)) {
        return DAGU_RTC_ERR_BUS;
    }
    for (attempt = 1U; attempt < (UINT32)DAGU_RTC_READ_TRIES; attempt++) {
        if (!read(context, (UINT32)DAGU_RTC_REG_READ0, (UINT32)DAGU_RTC_READ_BYTES, &next)) {
            return DAGU_RTC_ERR_BUS;
        }
        if (daguRtcCounterStepOk(previous, next)) {
            *outCounter = next;
            return DAGU_RTC_OK;
        }
        previous = next;
    }
    return DAGU_RTC_ERR_UNSTABLE;
}

/* Which candidate is the wall time, in one place so the console, the boot probe and the clock
 * callback can never disagree:
 *
 *   1. counter + learned offset, when both exist and the sum is in range;
 *   2. the counter alone, when it is a plausible Unix time (the normal dagu case: Android left the
 *      PM8150 counting real seconds);
 *   3. the build epoch, which is what makes a first boot after a dead coin cell land on the kernel's
 *      own build date instead of 1970;
 *   4. nothing, which the caller must report rather than invent a value for. */
static inline DaguRtcStatus daguRtcResolveWall(UINT32 counter, BOOL haveCounter, BOOL haveOffset,
                                               INT64 offset, UINT64 buildEpoch, UINT64 *outWall,
                                               DaguRtcSource *outSource)
{
    if (outWall != NULL) {
        *outWall = 0ULL;
    }
    if (outSource != NULL) {
        *outSource = DAGU_RTC_SOURCE_NONE;
    }
    if (outWall == NULL) {
        return DAGU_RTC_ERR_ARGUMENT;
    }

    if (haveCounter && haveOffset) {
        const INT64 sum = (INT64)counter + offset;
        if ((sum > 0) && daguRtcRangeOk((UINT64)sum)) {
            *outWall = (UINT64)sum;
            if (outSource != NULL) {
                *outSource = DAGU_RTC_SOURCE_OFFSET;
            }
            return DAGU_RTC_OK;
        }
    }
    if (haveCounter && daguRtcRangeOk((UINT64)counter)) {
        *outWall = (UINT64)counter;
        if (outSource != NULL) {
            *outSource = DAGU_RTC_SOURCE_COUNTER;
        }
        return DAGU_RTC_OK;
    }
    if (daguRtcRangeOk(buildEpoch)) {
        *outWall = buildEpoch;
        if (outSource != NULL) {
            *outSource = DAGU_RTC_SOURCE_BUILD_EPOCH;
        }
        return DAGU_RTC_OK;
    }
    return DAGU_RTC_ERR_RANGE;
}

/* The offset a settime teaches: wall - counter. The sign can be either way (the counter is
 * unsynchronised hardware), so it is kept as INT64 and only the *wall* is range-checked -- refusing
 * a legitimate correction because the PMIC runs ahead of the system would be worse than storing a
 * negative offset. */
static inline DaguRtcStatus daguRtcOffsetForWall(UINT64 wall, UINT32 counter, INT64 *outOffset)
{
    if (outOffset != NULL) {
        *outOffset = 0;
    }
    if (outOffset == NULL) {
        return DAGU_RTC_ERR_ARGUMENT;
    }
    if (!daguRtcRangeOk(wall)) {
        return DAGU_RTC_ERR_RANGE;
    }
    *outOffset = (INT64)wall - (INT64)(UINT64)counter;
    return DAGU_RTC_OK;
}

/* ---- the 32-bit offset word a declared SDAM cell or a stored record would carry -------------
 *
 * dagu declares no such cell (see the header comment), so these two are not on the boot path; they
 * are the validated shape a board with one would use, and they are tested so that "read a cell and
 * add it" can never be written without an emptiness test and a clamp. */

/* Encode wall - counter into the word. A 32-bit cell cannot hold a negative offset or one of two
 * billion seconds, and both are refused rather than truncated. */
static inline DaguRtcStatus daguRtcOffsetWordForWall(UINT32 counter, UINT64 wall, UINT32 *outWord)
{
    UINT64 delta;

    if (outWord != NULL) {
        *outWord = 0U;
    }
    if (outWord == NULL) {
        return DAGU_RTC_ERR_ARGUMENT;
    }
    if (!daguRtcRangeOk(wall) || (wall <= (UINT64)counter)) {
        return DAGU_RTC_ERR_RANGE;
    }
    delta = wall - (UINT64)counter;
    if (delta > DAGU_RTC_OFFSET_WORD_MAX) {
        return DAGU_RTC_ERR_RANGE;
    }
    *outWord = (UINT32)delta;
    return DAGU_RTC_OK;
}

/* Decode such a word against a live counter. Zero is EMPTY ("nothing recorded"), anything whose sum
 * leaves the window is RANGE -- the two answers a caller must not merge, because only the first one
 * means "safe to write a fresh offset there". */
static inline DaguRtcStatus daguRtcCheckOffsetWord(UINT32 counter, UINT32 word, UINT64 *outWall)
{
    UINT64 sum;

    if (outWall != NULL) {
        *outWall = 0ULL;
    }
    if (outWall == NULL) {
        return DAGU_RTC_ERR_ARGUMENT;
    }
    if (word == 0U) {
        return DAGU_RTC_ERR_EMPTY;
    }
    sum = (UINT64)counter + (UINT64)word;
    if (!daguRtcRangeOk(sum)) {
        return DAGU_RTC_ERR_RANGE;
    }
    *outWall = sum;
    return DAGU_RTC_OK;
}

#endif /* DAGU_RTC_CORE_H */

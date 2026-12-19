/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* S2-A SoC thermals: the pure part of the SM8250 TSENS0/TSENS1 collector.
 *
 * Everything that has to be *right* about a temperature reading -- which bit says "this
 * sample is valid", how a 12-bit two's-complement code becomes milli-degree Celsius, how
 * three back-to-back reads collapse into one believable number, and how 25 channels become
 * the four zones an operator actually watches -- is decided here, in a header with no IOKit,
 * no MMIO access and no floating point. DaguTsens.cpp maps the two TM windows and calls in;
 * the host test drives these same functions with synthetic register words.
 *
 * The register facts below are frozen from the S0-C disassembly of `tsens2xxx_get_temp`
 * (`0x0C263000`/`0x0C265000` TM, `0x0C222000`/`0x0C223000` SROT):
 *   - SROT + 0x04 bit 0  TSENS_EN. ABL sets it; XNU only reads it (DaguTsens.h red line).
 *   - TM + 0x0E4 bit 3   TRDY. Clear means this round is not ready: skip the round.
 *   - TM + 0xA0 + 4*sid  one sensor word: bit 21 valid, bits 11..0 the code.
 *   - code               12-bit two's complement, unit 0.1 C -> milliC = code * 100.
 *
 * The three-read rule is the vendor driver's: filter the words whose bit 21 is clear, take
 * the median when all three survive, and fall back to the mean of two (or the single
 * survivor) when the FIFO dropped samples. A round where every read was invalid is a
 * failure, never a zero: publishing 0 C on a dead bus is exactly how a thermal policy ends
 * up deciding the SoC is freezing.
 *
 * Like DaguHallCore.h this is a C++ header (nullptr/true/false); every consumer is a .cpp
 * collector or a host test, never a .c file.
 */
#ifndef DAGU_TSENS_CORE_H
#define DAGU_TSENS_CORE_H

#include "types.h"

/* ---- hardware facts (S0-C frozen) -------------------------------------- */

/* TSENS0 and TSENS1 expose different channel counts: the AP FDT references 0..15 on
 * instance 0 and 0..8 on instance 1. A poll only walks the channels the board declares. */
#define DAGU_TSENS0_CHANNELS ((UINT32)16u)
#define DAGU_TSENS1_CHANNELS ((UINT32)9u)
#define DAGU_TSENS_CHANNELS (DAGU_TSENS0_CHANNELS + DAGU_TSENS1_CHANNELS)

/* Offsets inside each 4 KiB window. The TM window is mapped whole (the vendor driver reads
 * up to 0xE4); only these three are touched, and only with loads. */
#define DAGU_TSENS_SROT_EN ((UINT32)0x04u)
#define DAGU_TSENS_SROT_EN_BIT ((UINT32)0x1u)
#define DAGU_TSENS_TM_TRDY ((UINT32)0x0E4u)
#define DAGU_TSENS_TM_TRDY_BIT ((UINT32)0x8u)
#define DAGU_TSENS_TM_SAMPLE_BASE ((UINT32)0xA0u)
#define DAGU_TSENS_TM_SAMPLE_STRIDE ((UINT32)0x4u)

/* One sensor word. Bits above 21 are not part of the contract and are masked off; bit 21 is
 * the "this sample came out of a completed conversion" flag, not an error flag. */
#define DAGU_TSENS_SAMPLE_VALID_BIT ((UINT32)0x00200000u)
#define DAGU_TSENS_SAMPLE_RAW_MASK ((UINT32)0x0FFFu)
#define DAGU_TSENS_SAMPLE_SIGN_BIT ((UINT32)0x800u)
#define DAGU_TSENS_SAMPLE_SIGN_EXTEND ((UINT32)0xFFFFF000u)

/* 0.1 C per code. milliC = code * 100. */
#define DAGU_TSENS_MILLI_C_PER_CODE ((INT32)100)

/* The full 12-bit two's-complement range, in milliC: -2048 * 100 .. +2047 * 100. A decoded
 * value outside it means the register did not hold a TSENS code at all, so the channel is
 * dropped instead of being folded into a summary. */
#define DAGU_TSENS_MILLI_C_MIN ((INT32)-204800)
#define DAGU_TSENS_MILLI_C_MAX ((INT32)204700)

/* What the hub may be told. DaguSensorTypes.h freezes the temp channel at milliC and the
 * design doc bounds it to a plausible silicon range; a reading outside it is a bus/decoder
 * fault, so the collector publishes nothing rather than a value a thermal policy would act
 * on. */
#define DAGU_TSENS_HUB_MILLI_C_MIN ((INT32)-40000)
#define DAGU_TSENS_HUB_MILLI_C_MAX ((INT32)125000)

/* Consecutive samples per channel per round (vendor `tsens2xxx_get_temp`). */
#define DAGU_TSENS_SAMPLE_READS ((UINT32)3u)

/* ---- per-word predicates ----------------------------------------------- */

/* SROT bit 0 at bring-up: FALSE means another stage never enabled the block, so this
 * instance is unusable and must not be written to (see DaguTsens.h). */
static inline BOOL dagu_tsens_srot_enabled(UINT32 srotEn)
{
    return ((srotEn & DAGU_TSENS_SROT_EN_BIT) != 0u);
}

/* TRDY bit 3: FALSE makes the whole round "not ready". */
static inline BOOL dagu_tsens_trdy_ready(UINT32 trdy)
{
    return ((trdy & DAGU_TSENS_TM_TRDY_BIT) != 0u);
}

/* Decode one sensor word into milli-degree Celsius. Returns FALSE -- and leaves *milliC
 * untouched -- when bit 21 says the sample is not valid, so a caller can never fold a stale
 * FIFO word into a summary by forgetting the check. */
static inline BOOL dagu_tsens_decode_sample(UINT32 raw, INT32 *milliC)
{
    if (milliC == nullptr) {
        return false;
    }
    if ((raw & DAGU_TSENS_SAMPLE_VALID_BIT) == 0u) {
        return false;
    }

    const UINT32 code = raw & DAGU_TSENS_SAMPLE_RAW_MASK;
    INT32 signedCode = (INT32)code;
    if ((code & DAGU_TSENS_SAMPLE_SIGN_BIT) != 0u) {
        /* 12-bit two's complement: extend bit 11 through the INT32 sign bits. */
        signedCode = (INT32)(code | DAGU_TSENS_SAMPLE_SIGN_EXTEND);
    }
    *milliC = signedCode * DAGU_TSENS_MILLI_C_PER_CODE;
    return true;
}

/* The decoded value has to be inside the 12-bit range the encoding can express. Always true
 * for a well-formed word; it exists because the summary must not trust its caller. */
static inline BOOL dagu_tsens_sample_in_range(INT32 milliC)
{
    return (milliC >= DAGU_TSENS_MILLI_C_MIN) && (milliC <= DAGU_TSENS_MILLI_C_MAX);
}

/* The range the hub accepts for `sensor.temp.*` (design 3.4 clamps to the same window). */
static inline BOOL dagu_tsens_hub_in_range(INT32 milliC)
{
    return (milliC >= DAGU_TSENS_HUB_MILLI_C_MIN) && (milliC <= DAGU_TSENS_HUB_MILLI_C_MAX);
}

/* ---- the three-sample rule --------------------------------------------- */

/* Collapse 1..3 valid milliC readings:
 *   3 -> median (a single outlier -- a neighbouring block's conversion or a race with the
 *        FIFO -- cannot move the result),
 *   2 -> mean (the vendor driver's fallback; integer division truncates toward zero),
 *   1 -> that value.
 * 0 (or 4+, i.e. a caller bug) is a failure and never writes *out. */
static inline BOOL dagu_tsens_pick(const INT32 *values, UINT8 count, INT32 *out)
{
    if ((values == nullptr) || (out == nullptr)) {
        return false;
    }
    if (count == 1u) {
        *out = values[0];
        return true;
    }
    if (count == 2u) {
        *out = (values[0] + values[1]) / 2;
        return true;
    }
    if (count == 3u) {
        /* Three-element sort; the middle one is the median. */
        INT32 a = values[0];
        INT32 b = values[1];
        INT32 c = values[2];
        INT32 swap = 0;
        if (a > b) {
            swap = a;
            a = b;
            b = swap;
        }
        if (b > c) {
            swap = b;
            b = c;
            c = swap;
        }
        if (a > b) {
            swap = a;
            a = b;
            b = swap;
        }
        *out = b;
        return true;
    }
    return false;
}

/* The whole inner loop of the collector: three raw sensor words in, one believable milliC
 * out (FALSE when all three were invalid). Kept here so the host test exercises exactly the
 * sequence the kernel runs, filtering included. */
static inline BOOL dagu_tsens_combine3(const UINT32 *raw, INT32 *milliC)
{
    if ((raw == nullptr) || (milliC == nullptr)) {
        return false;
    }

    INT32 picks[DAGU_TSENS_SAMPLE_READS] = {0, 0, 0};
    UINT8 count = 0u;
    for (UINT32 index = 0u; index < DAGU_TSENS_SAMPLE_READS; ++index) {
        INT32 value = 0;
        if (dagu_tsens_decode_sample(raw[index], &value) == false) {
            continue;
        }
        if (dagu_tsens_sample_in_range(value) == false) {
            continue;
        }
        if (count < (UINT8)DAGU_TSENS_SAMPLE_READS) {
            picks[count] = value;
            ++count;
        }
    }
    return dagu_tsens_pick(picks, count, milliC);
}

/* ---- channel identity and the zone summary ----------------------------- */

/* FDT labels, in the order the channels are read. These are board facts (S0-C froze the
 * sensor IDs), not decoration: a bench log that says "channel 9" cannot be compared with
 * the vendor DT. "?" only for an out-of-range channel, which cannot happen in a poll. */
static inline const CHAR8 *dagu_tsens_sensor_name(UINT32 instance, UINT32 sid)
{
    if (instance == 0u) {
        switch (sid) {
            case 0u: return "aoss0";
            case 1u: return "cpu-0-0";
            case 2u: return "cpu-0-1";
            case 3u: return "cpu-0-2";
            case 4u: return "cpu-0-3";
            case 5u: return "cpuss-0";
            case 6u: return "cpuss-1";
            case 7u: return "cpu-1-0";
            case 8u: return "cpu-1-1";
            case 9u: return "cpu-1-2";
            case 10u: return "cpu-1-3";
            case 11u: return "cpu-1-4";
            case 12u: return "cpu-1-5";
            case 13u: return "cpu-1-6";
            case 14u: return "cpu-1-7";
            case 15u: return "gpuss-0";
            default: return "?";
        }
    }
    if (instance == 1u) {
        switch (sid) {
            case 0u: return "aoss-1";
            case 1u: return "cwlan";
            case 2u: return "video";
            case 3u: return "ddr";
            case 4u: return "q6-hvx";
            case 5u: return "camera";
            case 6u: return "cmpss";
            case 7u: return "npu";
            case 8u: return "gpuss-1";
            default: return "?";
        }
    }
    return "?";
}

/* Per-logical-core CPU temperatures. SM8250 has 8 logical CPUs; the FDT names the TSENS0
 * sensors cpu-0-0..3 (CPU0..3, one sensor each) and cpu-1-0..7 (CPU4..7, two sensors each).
 *
 * The pairing is frozen from the FDT's own cooling maps (fdt.dts thermal-zones, not a guess):
 *   cpu-1-0-step and cpu-1-4-step both cool with cpu4-isolate;
 *   cpu-1-1-step and cpu-1-5-step both cool with cpu5-isolate;
 *   cpu-1-2-step and cpu-1-6-step both cool with cpu6-isolate;
 *   cpu-1-3-step and cpu-1-7-step both cool with cpu7-isolate.
 * (Each big-core step zone also lists the shared cpu7_notify cooling device; the per-core
 * isolate is the discriminator.) A core with two probes reports the maximum of the two, so a
 * hot spot cannot hide behind its twin. */
#define DAGU_TSENS_CPU_CORE_COUNT ((UINT32)8u)

/* Logical core (0..7) that a (instance, sid) probe belongs to, or DAGU_TSENS_CPU_CORE_COUNT
 * for a non-CPU channel. Only TSENS0 carries CPU probes. */
static inline UINT32 dagu_tsens_cpu_core_of_sid(UINT32 instance, UINT32 sid)
{
    if (instance != 0u) {
        return DAGU_TSENS_CPU_CORE_COUNT;
    }
    switch (sid) {
        case 1u: return 0u; /* cpu-0-0 -> CPU0 */
        case 2u: return 1u; /* cpu-0-1 -> CPU1 */
        case 3u: return 2u; /* cpu-0-2 -> CPU2 */
        case 4u: return 3u; /* cpu-0-3 -> CPU3 */
        case 7u:
        case 11u: return 4u; /* cpu-1-0 / cpu-1-4 -> CPU4 */
        case 8u:
        case 12u: return 5u; /* cpu-1-1 / cpu-1-5 -> CPU5 */
        case 9u:
        case 13u: return 6u; /* cpu-1-2 / cpu-1-6 -> CPU6 */
        case 10u:
        case 14u: return 7u; /* cpu-1-3 / cpu-1-7 -> CPU7 */
        default: return DAGU_TSENS_CPU_CORE_COUNT;
    }
}

/* One round's per-channel result, as the collector fills it. Index 0..15 is TSENS0,
 * 16..24 is TSENS1 in the summary below. */
struct DaguTsensRound {
    BOOL ready0; /* TRDY bit 3 for TSENS0 this round */
    BOOL ready1;
    INT32 milliC0[DAGU_TSENS0_CHANNELS];
    BOOL valid0[DAGU_TSENS0_CHANNELS];
    INT32 milliC1[DAGU_TSENS1_CHANNELS];
    BOOL valid1[DAGU_TSENS1_CHANNELS];
};

/* The four zones an operator/policy watches, plus the full per-channel picture for the
 * HWMonitor nodes and a bench log. `valid` means "at least one channel was plausible this
 * round"; a role's `has*` flag is independent, so a board whose GPU channel is silent does
 * not report gpuMaxMilliC = 0. */
struct DaguTsensSummary {
    BOOL valid;
    UINT32 round; /* monotonic: incremented by every dagu_tsens_summarize() call */
    BOOL tsens0Ready;
    BOOL tsens1Ready;
    UINT8 tsens0ValidCount;
    UINT8 tsens1ValidCount;
    BOOL hasCpu;
    BOOL hasGpu;
    BOOL hasDdr;
    BOOL hasWlan;
    INT32 cpuMaxMilliC; /* TSENS0 1..14 maximum (the cluster cores) */
    BOOL hasCpuCore[DAGU_TSENS_CPU_CORE_COUNT];
    INT32 cpuCoreMilliC[DAGU_TSENS_CPU_CORE_COUNT]; /* logical CPU0..7, max of a core's probes */
    BOOL hasVideo;
    INT32 videoMilliC;  /* TSENS1 2 */
    INT32 gpuMaxMilliC; /* max(TSENS0 15, TSENS1 8) */
    INT32 ddrMilliC;    /* TSENS1 3 */
    INT32 wlanMilliC;   /* TSENS1 1 */
    INT32 socMaxMilliC; /* every plausible channel on both instances */
    INT32 channelMilliC[DAGU_TSENS_CHANNELS]; /* 0..15 TSENS0, 16..24 TSENS1 */
    BOOL channelValid[DAGU_TSENS_CHANNELS];
};

/* Zero everything, including the channel arrays. Written as a loop rather than a
 * `= { 0 }` member initialiser so the same helper serves a zeroed stack copy and the
 * collector's file-scope instance. */
static inline VOID dagu_tsens_summary_reset(DaguTsensSummary *out)
{
    if (out == nullptr) {
        return;
    }
    out->valid = false;
    out->round = 0u;
    out->tsens0Ready = false;
    out->tsens1Ready = false;
    out->tsens0ValidCount = 0u;
    out->tsens1ValidCount = 0u;
    out->hasCpu = false;
    out->hasGpu = false;
    out->hasDdr = false;
    out->hasWlan = false;
    out->hasVideo = false;
    out->cpuMaxMilliC = 0;
    for (UINT32 core = 0u; core < DAGU_TSENS_CPU_CORE_COUNT; ++core) {
        out->hasCpuCore[core] = false;
        out->cpuCoreMilliC[core] = 0;
    }
    out->videoMilliC = 0;
    out->gpuMaxMilliC = 0;
    out->ddrMilliC = 0;
    out->wlanMilliC = 0;
    out->socMaxMilliC = 0;
    for (UINT32 index = 0u; index < DAGU_TSENS_CHANNELS; ++index) {
        out->channelMilliC[index] = 0;
        out->channelValid[index] = false;
    }
}

/* Linear channel index used by the summary arrays: 0..15 TSENS0, 16..24 TSENS1.
 * Returns DAGU_TSENS_CHANNELS for a channel the board does not declare. */
static inline UINT32 dagu_tsens_channel_index(UINT32 instance, UINT32 sid)
{
    if ((instance == 0u) && (sid < DAGU_TSENS0_CHANNELS)) {
        return sid;
    }
    if ((instance == 1u) && (sid < DAGU_TSENS1_CHANNELS)) {
        return DAGU_TSENS0_CHANNELS + sid;
    }
    return DAGU_TSENS_CHANNELS;
}

/* Fold one round into the zone summary. Pure: the only state it carries between calls is
 * `out->round`, so the collector can keep the struct at file scope and a host test can drive
 * it from a zeroed local. Channels that are invalid, or whose value is outside the 12-bit
 * encoding range, are dropped here as well -- the summary is the last gate before a thermal
 * policy sees a number. A NULL round zeroes the result (and still advances round); a NULL
 * out is ignored. */
static inline VOID dagu_tsens_summarize(const DaguTsensRound *round, DaguTsensSummary *out)
{
    if (out == nullptr) {
        return;
    }

    const UINT32 previousRound = out->round;
    dagu_tsens_summary_reset(out);
    out->round = previousRound + 1u;
    if (round == nullptr) {
        return;
    }

    out->tsens0Ready = round->ready0;
    out->tsens1Ready = round->ready1;

    INT32 socMax = 0;
    INT32 cpuMax = 0;
    INT32 gpuMax = 0;
    INT32 ddrMilliC = 0;
    INT32 wlanMilliC = 0;
    INT32 videoMilliC = 0;
    INT32 cpuCoreMax[DAGU_TSENS_CPU_CORE_COUNT];
    BOOL haveCpuCore[DAGU_TSENS_CPU_CORE_COUNT];
    BOOL haveSoc = false;
    BOOL haveCpu = false;
    BOOL haveGpu = false;
    BOOL haveDdr = false;
    BOOL haveWlan = false;
    BOOL haveVideo = false;
    for (UINT32 core = 0u; core < DAGU_TSENS_CPU_CORE_COUNT; ++core) {
        cpuCoreMax[core] = 0;
        haveCpuCore[core] = false;
    }

    for (UINT32 sid = 0u; sid < DAGU_TSENS0_CHANNELS; ++sid) {
        if (round->valid0[sid] == false) {
            continue;
        }
        const INT32 value = round->milliC0[sid];
        if (dagu_tsens_sample_in_range(value) == false) {
            continue;
        }

        const UINT32 index = dagu_tsens_channel_index(0u, sid);
        out->channelMilliC[index] = value;
        out->channelValid[index] = true;
        ++out->tsens0ValidCount;

        if ((haveSoc == false) || (value > socMax)) {
            socMax = value;
            haveSoc = true;
        }
        /* The two cluster core groups (cpu-0-* and cpu-1-*) plus cpuss-*; sensor 0 is the
         * always-on island and 15 is the GPU, both handled separately. */
        if ((sid >= 1u) && (sid <= 14u)) {
            if ((haveCpu == false) || (value > cpuMax)) {
                cpuMax = value;
                haveCpu = true;
            }
        } else if (sid == 15u) {
            if ((haveGpu == false) || (value > gpuMax)) {
                gpuMax = value;
                haveGpu = true;
            }
        }

        /* Per-logical-core view: one probe for CPU0..3, the max of two for CPU4..7. */
        const UINT32 core = dagu_tsens_cpu_core_of_sid(0u, sid);
        if (core < DAGU_TSENS_CPU_CORE_COUNT) {
            if ((haveCpuCore[core] == false) || (value > cpuCoreMax[core])) {
                cpuCoreMax[core] = value;
                haveCpuCore[core] = true;
            }
        }
    }

    for (UINT32 sid = 0u; sid < DAGU_TSENS1_CHANNELS; ++sid) {
        if (round->valid1[sid] == false) {
            continue;
        }
        const INT32 value = round->milliC1[sid];
        if (dagu_tsens_sample_in_range(value) == false) {
            continue;
        }

        const UINT32 index = dagu_tsens_channel_index(1u, sid);
        out->channelMilliC[index] = value;
        out->channelValid[index] = true;
        ++out->tsens1ValidCount;

        if ((haveSoc == false) || (value > socMax)) {
            socMax = value;
            haveSoc = true;
        }
        switch (sid) {
            case 1u: /* cwlan */
                wlanMilliC = value;
                haveWlan = true;
                break;
            case 2u: /* video */
                videoMilliC = value;
                haveVideo = true;
                break;
            case 3u: /* ddr */
                ddrMilliC = value;
                haveDdr = true;
                break;
            case 8u: /* gpuss-1: the second half of the GPU zone */
                if ((haveGpu == false) || (value > gpuMax)) {
                    gpuMax = value;
                    haveGpu = true;
                }
                break;
            default:
                break;
        }
    }

    out->valid = haveSoc;
    out->hasCpu = haveCpu;
    out->hasGpu = haveGpu;
    out->hasDdr = haveDdr;
    out->hasWlan = haveWlan;
    out->hasVideo = haveVideo;
    for (UINT32 core = 0u; core < DAGU_TSENS_CPU_CORE_COUNT; ++core) {
        out->hasCpuCore[core] = haveCpuCore[core];
        out->cpuCoreMilliC[core] = haveCpuCore[core] ? cpuCoreMax[core] : 0;
    }
    out->videoMilliC = haveVideo ? videoMilliC : 0;
    out->cpuMaxMilliC = haveCpu ? cpuMax : 0;
    out->gpuMaxMilliC = haveGpu ? gpuMax : 0;
    out->ddrMilliC = haveDdr ? ddrMilliC : 0;
    out->wlanMilliC = haveWlan ? wlanMilliC : 0;
    out->socMaxMilliC = haveSoc ? socMax : 0;
}

#endif /* DAGU_TSENS_CORE_H */

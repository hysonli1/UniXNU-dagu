/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the pure TSENS core (no IOKit/MMIO): DaguTsensCore.h.
 *
 * Covers the whole decision surface between a raw sensor word and the zone summary the hub and
 * HWMonitor see:
 *   1. the frozen platform constants (a typo here is a silent, wrong temperature on device);
 *   2. SROT/TRDY bit tests;
 *   3. 12-bit two's-complement decode: zero, positive, negative, both extremes, the sign bit
 *      alone, garbage above bit 21, and the invalid (bit 21 clear) path leaving *out untouched;
 *   4. the three-read rule: all-valid median, one/two survivors, and zero survivors;
 *   5. the plausibility windows (12-bit encoding range and the narrower hub range);
 *   6. channel identity/index mapping;
 *   7. zone aggregation, independent has* flags, out-of-range channels rejected, NULL inputs
 *      and the monotonic round counter;
 *   8. logical CPU0..7 mapping (two big-core probes take max) and the TSENS1 video channel.
 *
 * Build (host):
 *   clang++ -std=c++17 -Wall -Wextra -Werror \
 *       -I package/core/Common -I package/drivers/Sensors/qcom/tsens \
 *       package/drivers/Sensors/tests/sensors_tsens_test.cpp -o /tmp/sensors_tsens_test
 */
#include <cstdio>
#include <string_view>

#include "DaguTsensCore.h"

static int gFail;
static int gPass;

#define CHECK(x)                                                    \
    do {                                                            \
        if (x) {                                                    \
            ++gPass;                                                \
        } else {                                                    \
            ++gFail;                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
        }                                                           \
    } while (0)

static UINT32 validWord(UINT32 code12)
{
    return DAGU_TSENS_SAMPLE_VALID_BIT | (code12 & DAGU_TSENS_SAMPLE_RAW_MASK);
}

/* 1. The platform contract: offsets, bits and channel counts from the S0-C disassembly. */
static void test_platformFacts(VOID)
{
    CHECK(DAGU_TSENS0_CHANNELS == 16u);
    CHECK(DAGU_TSENS1_CHANNELS == 9u);
    CHECK(DAGU_TSENS_CHANNELS == 25u);

    CHECK(DAGU_TSENS_SROT_EN == 0x04u);
    CHECK(DAGU_TSENS_SROT_EN_BIT == 0x1u);
    CHECK(DAGU_TSENS_TM_TRDY == 0x0E4u);
    CHECK(DAGU_TSENS_TM_TRDY_BIT == 0x8u);
    CHECK(DAGU_TSENS_TM_SAMPLE_BASE == 0xA0u);
    CHECK(DAGU_TSENS_TM_SAMPLE_STRIDE == 0x4u);

    CHECK(DAGU_TSENS_SAMPLE_VALID_BIT == 0x00200000u);
    CHECK(DAGU_TSENS_SAMPLE_RAW_MASK == 0x0FFFu);
    CHECK(DAGU_TSENS_SAMPLE_SIGN_BIT == 0x800u);
    CHECK(DAGU_TSENS_SAMPLE_READS == 3u);

    /* The highest sample register (sid 15) and TRDY must both fit the mapped 4 KiB window. */
    CHECK((DAGU_TSENS_TM_SAMPLE_BASE + (DAGU_TSENS_TM_SAMPLE_STRIDE * (DAGU_TSENS0_CHANNELS - 1u)) +
           4u) <= 0x1000u);
    CHECK((DAGU_TSENS_TM_TRDY + 4u) <= 0x1000u);

    CHECK(DAGU_TSENS_MILLI_C_MIN == -204800);
    CHECK(DAGU_TSENS_MILLI_C_MAX == 204700);
    CHECK(DAGU_TSENS_HUB_MILLI_C_MIN == -40000);
    CHECK(DAGU_TSENS_HUB_MILLI_C_MAX == 125000);
}

/* 2. SROT enable and TRDY bit tests. */
static void test_gates(VOID)
{
    CHECK(dagu_tsens_srot_enabled(0x1u));
    CHECK(dagu_tsens_srot_enabled(0xFFFFFFFFu));
    CHECK(!dagu_tsens_srot_enabled(0x0u));
    CHECK(!dagu_tsens_srot_enabled(0xFFFFFFFEu)); /* every bit but bit 0 */

    CHECK(dagu_tsens_trdy_ready(0x8u));
    CHECK(dagu_tsens_trdy_ready(0xFu));
    CHECK(dagu_tsens_trdy_ready(0xFFFFFFFFu));
    CHECK(!dagu_tsens_trdy_ready(0x0u));
    CHECK(!dagu_tsens_trdy_ready(0x7u));
    CHECK(!dagu_tsens_trdy_ready(0xFFFFFFF7u)); /* bit 3 cleared, everything else set */
}

/* 3. Decode: sign extension, masking, and the invalid path. */
static void test_decode(VOID)
{
    INT32 value = 0;

    /* Zero is a legal temperature (0.0 C), not "no data". */
    CHECK(dagu_tsens_decode_sample(validWord(0x000u), &value));
    CHECK(value == 0);

    CHECK(dagu_tsens_decode_sample(validWord(0x320u), &value)); /* 800 -> 80.0 C */
    CHECK(value == 80000);

    CHECK(dagu_tsens_decode_sample(validWord(0x7FFu), &value)); /* +2047 -> +204.7 C */
    CHECK(value == 204700);

    CHECK(dagu_tsens_decode_sample(validWord(0x800u), &value)); /* -2048 -> -204.8 C */
    CHECK(value == -204800);

    CHECK(dagu_tsens_decode_sample(validWord(0xFFFu), &value)); /* -1 -> -0.1 C */
    CHECK(value == -100);

    CHECK(dagu_tsens_decode_sample(validWord(0x801u), &value)); /* -2047 -> -204.7 C */
    CHECK(value == -204700);

    /* Garbage in the upper bits (outside the documented 12-bit field) is masked off. */
    CHECK(dagu_tsens_decode_sample(0xFF200320u, &value));
    CHECK(value == 80000);

    /* bit 21 clear -> invalid, and *out is untouched. */
    value = 12345;
    CHECK(!dagu_tsens_decode_sample(0x00000320u, &value));
    CHECK(value == 12345);

    value = -777;
    CHECK(!dagu_tsens_decode_sample(0x001FFFFFu, &value)); /* every bit below 21 */
    CHECK(value == -777);

    CHECK(!dagu_tsens_decode_sample(DAGU_TSENS_SAMPLE_VALID_BIT, nullptr));
}

/* 4. The three-sample rule, driven at both levels (pick on values, combine3 on raw words). */
static void test_threeSampleRule(VOID)
{
    INT32 out = 0;

    /* Median, in every input order. */
    const INT32 ordered[3] = { 100, 200, 300 };
    const INT32 reversed[3] = { 300, 200, 100 };
    const INT32 shuffled[3] = { 200, 300, 100 };
    const INT32 withNegative[3] = { -100, 200, 0 };
    const INT32 withExtremes[3] = { 204700, -204800, 0 };

    CHECK(dagu_tsens_pick(ordered, 3u, &out) && out == 200);
    CHECK(dagu_tsens_pick(reversed, 3u, &out) && out == 200);
    CHECK(dagu_tsens_pick(shuffled, 3u, &out) && out == 200);
    CHECK(dagu_tsens_pick(withNegative, 3u, &out) && out == 0);
    CHECK(dagu_tsens_pick(withExtremes, 3u, &out) && out == 0);

    /* Two survivors: integer mean, truncating toward zero. */
    const INT32 pair[3] = { 50000, 50100, 0 };
    CHECK(dagu_tsens_pick(pair, 2u, &out) && out == 50050);
    const INT32 pairOdd[3] = { 1000, 2001, 0 };
    CHECK(dagu_tsens_pick(pairOdd, 2u, &out) && out == 1500);
    const INT32 pairNegative[3] = { -1000, -2001, 0 };
    CHECK(dagu_tsens_pick(pairNegative, 2u, &out) && out == -1500);

    /* One survivor. */
    const INT32 single[3] = { -12300, 0, 0 };
    CHECK(dagu_tsens_pick(single, 1u, &out) && out == -12300);

    /* No survivor / a caller bug / NULLs. */
    out = 4242;
    CHECK(!dagu_tsens_pick(single, 0u, &out));
    CHECK(out == 4242);
    CHECK(!dagu_tsens_pick(single, 4u, &out));
    CHECK(out == 4242);
    CHECK(!dagu_tsens_pick(nullptr, 3u, &out));
    CHECK(!dagu_tsens_pick(ordered, 3u, nullptr));

    /* combine3: register words in, filtered value out. */
    INT32 milliC = 0;
    const UINT32 allValid[3] = { validWord(0x320u), validWord(0x321u), validWord(0x322u) };
    CHECK(dagu_tsens_combine3(allValid, &milliC) && milliC == 80100); /* median of 800/801/802 */

    const UINT32 middleOnly[3] = { 0x00000320u, validWord(0x400u), 0x00000400u };
    CHECK(dagu_tsens_combine3(middleOnly, &milliC) && milliC == 102400);

    const UINT32 lastTwo[3] = { 0x00000320u, validWord(0x400u), validWord(0x402u) };
    CHECK(dagu_tsens_combine3(lastTwo, &milliC) && milliC == 102500); /* mean of 102400/102600 */

    const UINT32 noneValid[3] = { 0x00000000u, 0x000003FFu, 0x001FFFFFu };
    milliC = 777;
    CHECK(!dagu_tsens_combine3(noneValid, &milliC));
    CHECK(milliC == 777);

    CHECK(!dagu_tsens_combine3(nullptr, &milliC));
    CHECK(!dagu_tsens_combine3(allValid, nullptr));

    /* A valid word whose decoded value cannot come from a 12-bit field is rejected too; this is
     * defence in depth (the mask already bounds it), asserted through the summary below. */
    CHECK(dagu_tsens_sample_in_range(0) && dagu_tsens_sample_in_range(DAGU_TSENS_MILLI_C_MIN) &&
          dagu_tsens_sample_in_range(DAGU_TSENS_MILLI_C_MAX));
    CHECK(!dagu_tsens_sample_in_range(DAGU_TSENS_MILLI_C_MIN - 100));
    CHECK(!dagu_tsens_sample_in_range(DAGU_TSENS_MILLI_C_MAX + 100));
}

/* 5. The plausible windows: 12-bit encoding range, and the narrower hub contract. */
static void test_ranges(VOID)
{
    CHECK(dagu_tsens_sample_in_range(-204800));
    CHECK(dagu_tsens_sample_in_range(204700));
    CHECK(!dagu_tsens_sample_in_range(-204801));
    CHECK(!dagu_tsens_sample_in_range(204701));

    CHECK(dagu_tsens_hub_in_range(-40000));
    CHECK(dagu_tsens_hub_in_range(0));
    CHECK(dagu_tsens_hub_in_range(125000));
    CHECK(!dagu_tsens_hub_in_range(-40001));
    CHECK(!dagu_tsens_hub_in_range(125001));
    /* The hub window is the narrower one: every hub value is sample-plausible, not vice versa. */
    CHECK(dagu_tsens_sample_in_range(-40000) && dagu_tsens_sample_in_range(125000));
    CHECK(!dagu_tsens_hub_in_range(204700));
}

/* 6. Channel identity: linear index and the FDT names. */
static void test_channels(VOID)
{
    CHECK(dagu_tsens_channel_index(0u, 0u) == 0u);
    CHECK(dagu_tsens_channel_index(0u, 15u) == 15u);
    CHECK(dagu_tsens_channel_index(1u, 0u) == 16u);
    CHECK(dagu_tsens_channel_index(1u, 8u) == 24u);
    CHECK(dagu_tsens_channel_index(0u, 16u) == DAGU_TSENS_CHANNELS);
    CHECK(dagu_tsens_channel_index(1u, 9u) == DAGU_TSENS_CHANNELS);
    CHECK(dagu_tsens_channel_index(2u, 0u) == DAGU_TSENS_CHANNELS);

    CHECK(std::string_view(dagu_tsens_sensor_name(0u, 0u)) == "aoss0");
    CHECK(std::string_view(dagu_tsens_sensor_name(0u, 1u)) == "cpu-0-0");
    CHECK(std::string_view(dagu_tsens_sensor_name(0u, 4u)) == "cpu-0-3");
    CHECK(std::string_view(dagu_tsens_sensor_name(0u, 5u)) == "cpuss-0");
    CHECK(std::string_view(dagu_tsens_sensor_name(0u, 6u)) == "cpuss-1");
    CHECK(std::string_view(dagu_tsens_sensor_name(0u, 7u)) == "cpu-1-0");
    CHECK(std::string_view(dagu_tsens_sensor_name(0u, 14u)) == "cpu-1-7");
    CHECK(std::string_view(dagu_tsens_sensor_name(0u, 15u)) == "gpuss-0");

    CHECK(std::string_view(dagu_tsens_sensor_name(1u, 0u)) == "aoss-1");
    CHECK(std::string_view(dagu_tsens_sensor_name(1u, 1u)) == "cwlan");
    CHECK(std::string_view(dagu_tsens_sensor_name(1u, 2u)) == "video");
    CHECK(std::string_view(dagu_tsens_sensor_name(1u, 3u)) == "ddr");
    CHECK(std::string_view(dagu_tsens_sensor_name(1u, 4u)) == "q6-hvx");
    CHECK(std::string_view(dagu_tsens_sensor_name(1u, 5u)) == "camera");
    CHECK(std::string_view(dagu_tsens_sensor_name(1u, 6u)) == "cmpss");
    CHECK(std::string_view(dagu_tsens_sensor_name(1u, 7u)) == "npu");
    CHECK(std::string_view(dagu_tsens_sensor_name(1u, 8u)) == "gpuss-1");

    CHECK(std::string_view(dagu_tsens_sensor_name(0u, 16u)) == "?");
    CHECK(std::string_view(dagu_tsens_sensor_name(1u, 9u)) == "?");
    CHECK(std::string_view(dagu_tsens_sensor_name(9u, 0u)) == "?");

    /* Logical CPU mapping (FDT step-zone cooling maps): CPU0..3 are the four cpu-0-* probes;
     * CPU4..7 each have two probes, cpu-1-N and cpu-1-(N+4). */
    CHECK(DAGU_TSENS_CPU_CORE_COUNT == 8u);
    CHECK(dagu_tsens_cpu_core_of_sid(0u, 1u) == 0u);
    CHECK(dagu_tsens_cpu_core_of_sid(0u, 2u) == 1u);
    CHECK(dagu_tsens_cpu_core_of_sid(0u, 3u) == 2u);
    CHECK(dagu_tsens_cpu_core_of_sid(0u, 4u) == 3u);
    for (UINT32 core = 4u; core < 8u; ++core) {
        const UINT32 first = 3u + core; /* cpu-1-0 at sid 7 for CPU4 */
        CHECK(dagu_tsens_cpu_core_of_sid(0u, first) == core);
        CHECK(dagu_tsens_cpu_core_of_sid(0u, first + 4u) == core);
    }
    CHECK(dagu_tsens_cpu_core_of_sid(0u, 0u) == DAGU_TSENS_CPU_CORE_COUNT);
    CHECK(dagu_tsens_cpu_core_of_sid(0u, 5u) == DAGU_TSENS_CPU_CORE_COUNT);
    CHECK(dagu_tsens_cpu_core_of_sid(0u, 6u) == DAGU_TSENS_CPU_CORE_COUNT);
    CHECK(dagu_tsens_cpu_core_of_sid(0u, 15u) == DAGU_TSENS_CPU_CORE_COUNT);
    CHECK(dagu_tsens_cpu_core_of_sid(1u, 2u) == DAGU_TSENS_CPU_CORE_COUNT); /* video is not a CPU */
    CHECK(dagu_tsens_cpu_core_of_sid(9u, 1u) == DAGU_TSENS_CPU_CORE_COUNT);
}

/* 8. Per-logical-core CPU0..7 and video temperature, independent of the zone maxima. */
static void test_cpuCoresAndVideo(VOID)
{
    DaguTsensSummary sum{};
    DaguTsensRound round{};
    round.ready0 = true;
    round.ready1 = true;

    /* CPU0 gets its single probe; CPU4's two probes collapse to the maximum. */
    round.milliC0[1] = 50000;
    round.valid0[1] = true; /* cpu-0-0 -> CPU0 */
    round.milliC0[7] = 55000;
    round.valid0[7] = true;  /* cpu-1-0 -> CPU4 */
    round.milliC0[11] = 60000;
    round.valid0[11] = true; /* cpu-1-4 -> CPU4 (hotter probe wins) */
    /* CPU5: the lower of its two probes must not become the result. */
    round.milliC0[8] = 57000;
    round.valid0[8] = true;
    round.milliC0[12] = 52000;
    round.valid0[12] = true;
    /* CPU7: one probe valid, the other absent. */
    round.milliC0[10] = 61000;
    round.valid0[10] = true;
    /* video: TSENS1 sid 2. */
    round.milliC1[2] = 47000;
    round.valid1[2] = true;

    dagu_tsens_summarize(&round, &sum);
    CHECK(sum.valid);
    CHECK(sum.hasCpuCore[0] && sum.cpuCoreMilliC[0] == 50000);
    CHECK(!sum.hasCpuCore[1]);
    CHECK(sum.hasCpuCore[4] && sum.cpuCoreMilliC[4] == 60000);
    CHECK(sum.hasCpuCore[5] && sum.cpuCoreMilliC[5] == 57000);
    CHECK(!sum.hasCpuCore[6]);
    CHECK(sum.hasCpuCore[7] && sum.cpuCoreMilliC[7] == 61000);
    CHECK(!sum.hasCpuCore[2] && sum.cpuCoreMilliC[2] == 0);
    CHECK(sum.hasVideo && sum.videoMilliC == 47000);

    /* Video and CPU cores are independent of their parent zones: the zone CPU max still folds
     * cpuss-* and every core probe, and video does not disturb GPU/DDR/WLAN. */
    CHECK(sum.hasCpu && sum.cpuMaxMilliC == 61000);
    CHECK(!sum.hasGpu && !sum.hasDdr && !sum.hasWlan);

    /* An invalid probe is dropped, including the hotter twin: CPU4 falls back to its survivor. */
    round.valid0[11] = false;
    round.milliC0[11] = 99000;
    round.valid0[1] = false; /* CPU0's only probe is gone in this round */
    dagu_tsens_summarize(&round, &sum);
    CHECK(sum.hasCpuCore[4] && sum.cpuCoreMilliC[4] == 55000);
    CHECK(sum.hasCpuCore[5] && sum.cpuCoreMilliC[5] == 57000);
    CHECK(!sum.hasCpuCore[0]); /* the whole round replaced, not accumulated */

    /* Video absent: hasVideo clear and the value is not a stale 0. */
    DaguTsensRound noVideo{};
    DaguTsensSummary noVideoSum{};
    dagu_tsens_summarize(&noVideo, &noVideoSum);
    CHECK(!noVideoSum.hasVideo && noVideoSum.videoMilliC == 0);
    CHECK(!noVideoSum.hasCpuCore[0] && noVideoSum.cpuCoreMilliC[0] == 0);

    /* Negative (cold) per-core readings keep their sign through the max. */
    DaguTsensRound cold{};
    cold.ready0 = true;
    cold.milliC0[7] = -12000;
    cold.valid0[7] = true;
    cold.milliC0[11] = -9000;
    cold.valid0[11] = true;
    DaguTsensSummary coldSum{};
    dagu_tsens_summarize(&cold, &coldSum);
    CHECK(coldSum.hasCpuCore[4] && coldSum.cpuCoreMilliC[4] == -9000);

    /* reset clears the new arrays too. */
    dagu_tsens_summary_reset(&sum);
    CHECK(!sum.hasCpuCore[0] && sum.cpuCoreMilliC[0] == 0);
    CHECK(!sum.hasCpuCore[4] && sum.cpuCoreMilliC[4] == 0);
    CHECK(!sum.hasVideo && sum.videoMilliC == 0);
}

/* 7. Zone aggregation. */
static void test_summary(VOID)
{
    DaguTsensSummary sum{};
    DaguTsensRound round{};

    /* Nothing valid: no zones, no soc max, and the round still advances. */
    dagu_tsens_summarize(&round, &sum);
    CHECK(sum.round == 1u);
    CHECK(!sum.valid);
    CHECK(!sum.tsens0Ready && !sum.tsens1Ready);
    CHECK(sum.tsens0ValidCount == 0u && sum.tsens1ValidCount == 0u);
    CHECK(!sum.hasCpu && !sum.hasGpu && !sum.hasDdr && !sum.hasWlan);
    CHECK(sum.cpuMaxMilliC == 0 && sum.gpuMaxMilliC == 0);
    CHECK(sum.ddrMilliC == 0 && sum.wlanMilliC == 0 && sum.socMaxMilliC == 0);
    CHECK(!sum.channelValid[0] && !sum.channelValid[24]);

    /* A full round: AOSS on both instances, CPU cores, the GPU pair, DDR and WLAN. */
    round.ready0 = true;
    round.ready1 = true;
    round.milliC0[0] = 45000;
    round.valid0[0] = true; /* aoss0: soc only, never CPU */
    round.milliC0[1] = 50000;
    round.valid0[1] = true; /* cpu-0-0 */
    round.milliC0[9] = 61000;
    round.valid0[9] = true; /* cpu-1-2 */
    round.milliC0[15] = 62000;
    round.valid0[15] = true; /* gpuss-0 */
    round.milliC1[0] = 44000;
    round.valid1[0] = true; /* aoss-1 */
    round.milliC1[1] = 40000;
    round.valid1[1] = true; /* cwlan */
    round.milliC1[3] = 43000;
    round.valid1[3] = true; /* ddr */
    round.milliC1[8] = 64000;
    round.valid1[8] = true; /* gpuss-1 */

    dagu_tsens_summarize(&round, &sum);
    CHECK(sum.round == 2u);
    CHECK(sum.valid);
    CHECK(sum.tsens0Ready && sum.tsens1Ready);
    CHECK(sum.tsens0ValidCount == 4u && sum.tsens1ValidCount == 4u);

    CHECK(sum.hasCpu && sum.cpuMaxMilliC == 61000);
    CHECK(sum.hasGpu && sum.gpuMaxMilliC == 64000); /* max(gpuss-0, gpuss-1) */
    CHECK(sum.hasDdr && sum.ddrMilliC == 43000);
    CHECK(sum.hasWlan && sum.wlanMilliC == 40000);
    CHECK(sum.socMaxMilliC == 64000); /* the whole-silicon maximum, AOSS included */

    CHECK(sum.channelValid[0] && sum.channelMilliC[0] == 45000);
    CHECK(sum.channelValid[9] && sum.channelMilliC[9] == 61000);
    CHECK(sum.channelValid[15] && sum.channelMilliC[15] == 62000);
    CHECK(sum.channelValid[16] && sum.channelMilliC[16] == 44000);
    CHECK(sum.channelValid[19] && sum.channelMilliC[19] == 43000);
    CHECK(sum.channelValid[24] && sum.channelMilliC[24] == 64000);

    /* Values outside the 12-bit encoding are dropped even when the caller marks them valid. */
    round.milliC0[2] = 300000;
    round.valid0[2] = true;
    round.milliC0[3] = -204801;
    round.valid0[3] = true;
    round.valid1[2] = true; /* q6-hvx: 0 mC is in range, keep it as a legal value */
    dagu_tsens_summarize(&round, &sum);
    CHECK(!sum.channelValid[2]);
    CHECK(!sum.channelValid[3]);
    CHECK(sum.channelValid[18] && sum.channelMilliC[18] == 0);
    CHECK(sum.tsens0ValidCount == 4u); /* still the four plausible channels */
    CHECK(sum.tsens1ValidCount == 5u);
    CHECK(sum.socMaxMilliC == 64000);

    /* Negative temperatures: the maximum of the cold channels, and the has* flag is set. */
    DaguTsensRound cold{};
    cold.ready0 = true;
    cold.milliC0[5] = -12000;
    cold.valid0[5] = true;
    cold.milliC0[6] = -5000;
    cold.valid0[6] = true;
    DaguTsensSummary coldSum{};
    dagu_tsens_summarize(&cold, &coldSum);
    CHECK(coldSum.valid);
    CHECK(coldSum.hasCpu && coldSum.cpuMaxMilliC == -5000);
    CHECK(!coldSum.hasGpu && !coldSum.hasDdr && !coldSum.hasWlan);
    CHECK(coldSum.socMaxMilliC == -5000);
    CHECK(!coldSum.tsens1Ready);

    /* A single role: DDR only, everything else independent. */
    DaguTsensRound ddrOnly{};
    ddrOnly.ready1 = true;
    ddrOnly.milliC1[3] = 41500;
    ddrOnly.valid1[3] = true;
    DaguTsensSummary ddrSum{};
    dagu_tsens_summarize(&ddrOnly, &ddrSum);
    CHECK(ddrSum.valid);
    CHECK(ddrSum.hasDdr && ddrSum.ddrMilliC == 41500);
    CHECK(!ddrSum.hasCpu && !ddrSum.hasGpu && !ddrSum.hasWlan);
    CHECK(ddrSum.socMaxMilliC == 41500);
    CHECK(!ddrSum.tsens0Ready && ddrSum.tsens1Ready);
    CHECK(ddrSum.channelValid[19] && !ddrSum.channelValid[3]);

    /* A NULL round zeroes the summary and still advances the counter; a NULL out is ignored. */
    const UINT32 advanced = sum.round;
    dagu_tsens_summarize(nullptr, &sum);
    CHECK(sum.round == advanced + 1u);
    CHECK(!sum.valid && sum.socMaxMilliC == 0);
    CHECK(!sum.channelValid[0] && sum.channelMilliC[19] == 0);
    dagu_tsens_summarize(&round, nullptr); /* must not crash */

    /* dagu_tsens_summary_reset() clears everything, round included. */
    dagu_tsens_summary_reset(&sum);
    CHECK(sum.round == 0u && !sum.valid);
    CHECK(sum.channelMilliC[15] == 0 && !sum.channelValid[15]);
}

int main(VOID)
{
    test_platformFacts();
    test_gates();
    test_decode();
    test_threeSampleRule();
    test_ranges();
    test_channels();
    test_summary();
    test_cpuCoresAndVideo();
    std::printf("sensors_tsens_test: %d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the pure PMIC ADC5 core (no IOKit, no SPMI, no device): DaguAdc5Core.h.
 *
 * Covers the whole decision surface between one completed conversion and the summary the
 * collector publishes:
 *   1. the frozen platform facts (PPIDs, register block, EOC field, Vref and full-scale code);
 *   2. the config-block arm rule and code assembly;
 *   3. 64-bit code -> microvolt conversion, including the 0x8000/over-full-scale paths;
 *   4. the die (1:1) and charger (inverted 1:4) gains;
 *   5. the 34-point 100k NTC table: every point, every midpoint, both clamps and monotonicity;
 *   6. the 9-channel table: identity by (pmic, reg), the skipped 0x4A, and the five roles;
 *   7. decode dispatch (error code, unknown kind, NULL out);
 *   8. the plausibility window and the summary fold (die = hottest of three, independent flags,
 *      round counter, NULL inputs) -- including the Wave 2-r3 role DAGU_ADC5_ROLE_WIFI: PM8150L
 *      0x4D, the DT's `wifi_therm`, published as sensor.adc.wifi (hasWifi/wifiMilliC).
 *
 * Build (host):
 *   clang++ -std=c++17 -Wall -Wextra -Werror \
 *       -I package/core/Common -I package/drivers/Sensors/qcom/adc \
 *       package/drivers/Sensors/tests/sensors_adc5_test.cpp -o /tmp/sensors_adc5_test
 */
#include <cstdio>

#include "DaguAdc5Core.h"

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

/* 1. The platform contract: PPIDs, registers, bits and the reference ratio. */
static void test_platformFacts(VOID)
{
    CHECK(DAGU_ADC5_PMIC_COUNT == 3u);
    CHECK(DAGU_ADC5_PMIC_8150 == 0u);
    CHECK(DAGU_ADC5_PMIC_8150B == 1u);
    CHECK(DAGU_ADC5_PMIC_8150L == 2u);

    CHECK(DAGU_ADC5_PPID_PM8150 == 0x031u);
    CHECK(DAGU_ADC5_PPID_PM8150B == 0x231u);
    CHECK(DAGU_ADC5_PPID_PM8150L == 0x431u);
    CHECK(dagu_adc5_pmic_ppid(DAGU_ADC5_PMIC_8150) == 0x031u);
    CHECK(dagu_adc5_pmic_ppid(DAGU_ADC5_PMIC_8150B) == 0x231u);
    CHECK(dagu_adc5_pmic_ppid(DAGU_ADC5_PMIC_8150L) == 0x431u);
    CHECK(dagu_adc5_pmic_ppid(DAGU_ADC5_PMIC_COUNT) == 0u);

    CHECK(dagu_adc5_pmic_name(DAGU_ADC5_PMIC_8150) != nullptr);
    CHECK(dagu_adc5_pmic_name(DAGU_ADC5_PMIC_8150)[0] == 'p');
    CHECK(dagu_adc5_pmic_name(DAGU_ADC5_PMIC_COUNT)[0] == '?');

    /* The conversion block: 0x42..0x46, with the channel at 0x44 and the enable bit at 0x46. */
    CHECK(DAGU_ADC5_REG_CONFIG == 0x42u);
    CHECK(DAGU_ADC5_CONFIG_BYTES == 5u);
    CHECK(DAGU_ADC5_CONFIG_CH_INDEX == 2u);
    CHECK(DAGU_ADC5_CONFIG_LAST_INDEX == 4u);
    CHECK(DAGU_ADC5_REG_CONFIG + DAGU_ADC5_CONFIG_CH_INDEX == 0x44u);
    CHECK(DAGU_ADC5_REG_CONFIG + DAGU_ADC5_CONFIG_LAST_INDEX == 0x46u);
    CHECK(DAGU_ADC5_CONFIG_ENABLE_BIT == 0x80u);
    CHECK(DAGU_ADC5_REG_START == 0x47u);
    CHECK(DAGU_ADC5_START_CMD == 0x80u);
    CHECK(DAGU_ADC5_REG_STATUS == 0x08u);
    CHECK(DAGU_ADC5_STATUS_MASK == 0x03u);
    CHECK(DAGU_ADC5_STATUS_EOC == 0x01u);
    CHECK(DAGU_ADC5_REG_DATA0 == 0x50u);
    CHECK(DAGU_ADC5_REG_DATA1 == 0x51u);
    CHECK(DAGU_ADC5_CODE_ERROR == 0x8000u);
    CHECK(DAGU_ADC5_CODE_FULL_SCALE == 0x7FFFu);

    CHECK(DAGU_ADC5_FULL_SCALE_CODE == 28900LL);
    CHECK(DAGU_ADC5_FULL_SCALE_CODE_HEX == 0x70E4u);
    CHECK(DAGU_ADC5_VREF_UV == 1875000LL);

    /* The EOC budget has to stay under the ~20 ms bound: 100 reads with 200 us between them. */
    CHECK(DAGU_ADC5_EOC_TRIES == 100u);
    CHECK(DAGU_ADC5_EOC_DELAY_US == 200u);
    CHECK((DAGU_ADC5_EOC_TRIES * DAGU_ADC5_EOC_DELAY_US) <= 20000u);
}

/* 2. Config arm + status/code predicates. */
static void test_words(VOID)
{
    /* EOC is exactly 0x01; 0x03 sets a reserved bit and must not read as finished. */
    CHECK(dagu_adc5_status_eoc(0x01u));
    CHECK(!dagu_adc5_status_eoc(0x00u));
    CHECK(!dagu_adc5_status_eoc(0x02u));
    CHECK(!dagu_adc5_status_eoc(0x03u));
    CHECK(!dagu_adc5_status_eoc(0xFFu));

    CHECK(dagu_adc5_code_is_error(0x8000u));
    CHECK(!dagu_adc5_code_is_error(0x7FFFu));
    CHECK(!dagu_adc5_code_is_error(0x0000u));

    CHECK(dagu_adc5_join_code(0x34u, 0x12u) == 0x1234u);
    CHECK(dagu_adc5_join_code(0xFFu, 0x00u) == 0x00FFu);
    CHECK(dagu_adc5_join_code(0x00u, 0x80u) == 0x8000u);

    /* Every other config byte is preserved; the channel lands at 0x44 and 0x46 gains bit 7. */
    UINT8 config[DAGU_ADC5_CONFIG_BYTES] = { 0x11u, 0x22u, 0x00u, 0x44u, 0x05u };
    dagu_adc5_arm_config(config, 0x4Du);
    CHECK(config[0] == 0x11u);
    CHECK(config[1] == 0x22u);
    CHECK(config[2] == 0x4Du);
    CHECK(config[3] == 0x44u);
    CHECK(config[4] == 0x85u);
    /* Idempotent: arming twice must not change anything else. */
    dagu_adc5_arm_config(config, 0x4Du);
    CHECK(config[2] == 0x4Du && config[4] == 0x85u);
    dagu_adc5_arm_config(nullptr, 0x06u); /* must not crash */
}

/* 3. code -> microvolts, 64-bit, with the out-of-range paths pinned to zero. */
static void test_codeToMicroVolt(VOID)
{
    CHECK(dagu_adc5_code_to_uv(0u) == 0LL);
    CHECK(dagu_adc5_code_to_uv(1u) == 64LL);
    CHECK(dagu_adc5_code_to_uv(1000u) == 64878LL);

    /* Half scale is exactly half of the 1.875 V reference. */
    CHECK(dagu_adc5_code_to_uv(14450u) == 937500LL);
    /* Full-scale code is exactly Vref. */
    CHECK(dagu_adc5_code_to_uv((UINT16)28900u) == 1875000LL);
    /* The top of the 15-bit domain. */
    CHECK(dagu_adc5_code_to_uv(0x7FFFu) == 2125886LL);

    /* 0x8000 is the error answer, anything above it is garbage: both read as 0 uV. */
    CHECK(dagu_adc5_code_to_uv(0x8000u) == 0LL);
    CHECK(dagu_adc5_code_to_uv(0x8001u) == 0LL);
    CHECK(dagu_adc5_code_to_uv(0xFFFFu) == 0LL);

    /* Monotonic over the whole valid domain (the vendor conversion has no inversions). */
    INT64 previous = -1LL;
    for (UINT32 code = 0u; code <= 0x7FFFu; code += 97u) {
        const INT64 value = dagu_adc5_code_to_uv((UINT16)code);
        CHECK(value >= previous);
        previous = value;
    }
}

/* 4. The two gain channels. */
static void test_gainChannels(VOID)
{
    /* die: mC = uV / 2 - 273150. 0 uV is absolute zero, 546300 uV is 0 C, 596300 uV is 25 C. */
    CHECK(dagu_adc5_die_temp_mc(0LL) == -273150);
    CHECK(dagu_adc5_die_temp_mc(546300LL) == 0);
    CHECK(dagu_adc5_die_temp_mc(596300LL) == 25000);
    CHECK(dagu_adc5_die_temp_mc(646300LL) == 50000);

    /* chg: mC = 377500 - uV / 4. 377500 mC at 0 uV, 25 C at 1410000 uV. */
    CHECK(dagu_adc5_chg_temp_mc(0LL) == 377500);
    CHECK(dagu_adc5_chg_temp_mc(1410000LL) == 25000);
    CHECK(dagu_adc5_chg_temp_mc(1875000LL) == -91250);
    CHECK(dagu_adc5_chg_temp_mc(100LL) == 377475); /* integer division, documented truncation */
}

/* 5. The NTC table: every point, every midpoint, both clamps, monotonicity. */
static void test_ntc(VOID)
{
    CHECK(DAGU_ADC5_NTC_POINTS == 34u);

    /* The table is descending in microvolts and ascending in milliC, with a 5000 mC step. */
    for (UINT32 index = 0u; index < (DAGU_ADC5_NTC_POINTS - 1u); ++index) {
        CHECK(gDaguAdc5NtcTable[index].microVolt > gDaguAdc5NtcTable[index + 1u].microVolt);
        CHECK(gDaguAdc5NtcTable[index].milliCelsius + 5000 ==
              gDaguAdc5NtcTable[index + 1u].milliCelsius);
    }
    CHECK(gDaguAdc5NtcTable[0].microVolt == 1831000 && gDaguAdc5NtcTable[0].milliCelsius == -40000);
    CHECK(gDaguAdc5NtcTable[8].microVolt == 1463000 && gDaguAdc5NtcTable[8].milliCelsius == 0);
    CHECK(gDaguAdc5NtcTable[33].microVolt == 46000 &&
          gDaguAdc5NtcTable[33].milliCelsius == 125000);

    /* Every table point decodes to its own temperature, exactly. */
    for (UINT32 index = 0u; index < DAGU_ADC5_NTC_POINTS; ++index) {
        CHECK(dagu_adc5_ntc_milli_c((INT64)gDaguAdc5NtcTable[index].microVolt) ==
              gDaguAdc5NtcTable[index].milliCelsius);
    }

    /* Every midpoint lands on the average of its two neighbours: interpolation, not rounding
     * to the nearer point. Every segment span is even, so the midpoint is representable. */
    for (UINT32 index = 0u; index < (DAGU_ADC5_NTC_POINTS - 1u); ++index) {
        const INT64 high = (INT64)gDaguAdc5NtcTable[index].microVolt;
        const INT64 low = (INT64)gDaguAdc5NtcTable[index + 1u].microVolt;
        const INT32 expected =
            gDaguAdc5NtcTable[index].milliCelsius +
            ((gDaguAdc5NtcTable[index + 1u].milliCelsius - gDaguAdc5NtcTable[index].milliCelsius) /
             2);
        CHECK(dagu_adc5_ntc_milli_c((high + low) / 2) == expected);
    }

    /* Clamps: above the first point is the coldest reading, below the last is the hottest. */
    CHECK(dagu_adc5_ntc_milli_c(1831000LL) == -40000);
    CHECK(dagu_adc5_ntc_milli_c(1900000LL) == -40000);
    CHECK(dagu_adc5_ntc_milli_c(9999999LL) == -40000);
    CHECK(dagu_adc5_ntc_milli_c(46000LL) == 125000);
    CHECK(dagu_adc5_ntc_milli_c(0LL) == 125000);
    CHECK(dagu_adc5_ntc_milli_c(-5LL) == 125000);

    /* Monotonic non-increasing across the whole table domain (a hotter NTC is a lower voltage). */
    INT32 previous = 200000;
    for (INT64 microVolt = 30000LL; microVolt <= 2000000LL; microVolt += 1373LL) {
        const INT32 value = dagu_adc5_ntc_milli_c(microVolt);
        CHECK(value <= previous);
        previous = value;
    }
}

/* 6. The 9 thermal channels: identity by (pmic, reg), 0x4A absent, five roles. */
static void test_channels(VOID)
{
    CHECK(DAGU_ADC5_CHANNEL_COUNT == 9u);
    CHECK(dagu_adc5_channel_at(DAGU_ADC5_CHANNEL_COUNT, nullptr) == FALSE);

    UINT32 perPmic[DAGU_ADC5_PMIC_COUNT] = { 0u, 0u, 0u };
    UINT32 skin = 0u;
    UINT32 quiet = 0u;
    UINT32 die = 0u;
    UINT32 chg = 0u;
    UINT32 wifi = 0u;
    UINT32 none = 0u;

    for (UINT32 index = 0u; index < DAGU_ADC5_CHANNEL_COUNT; ++index) {
        DaguAdc5ChannelDesc desc{};
        CHECK(dagu_adc5_channel_at(index, &desc));
        CHECK(desc.pmic < DAGU_ADC5_PMIC_COUNT);
        CHECK(desc.name != nullptr && desc.name[0] != '?');
        CHECK(desc.reg != 0x4Au); /* batt_therm belongs to the charger path */
        CHECK(desc.reg == 0x06u ? (desc.kind == DAGU_ADC5_KIND_DIE)
                                : (desc.kind != DAGU_ADC5_KIND_DIE));
        CHECK(desc.reg == 0x09u ? (desc.kind == DAGU_ADC5_KIND_CHG)
                                : (desc.kind != DAGU_ADC5_KIND_CHG));
        ++perPmic[desc.pmic];

        switch (desc.role) {
            case DAGU_ADC5_ROLE_SKIN: ++skin; break;
            case DAGU_ADC5_ROLE_QUIET: ++quiet; break;
            case DAGU_ADC5_ROLE_DIE: ++die; break;
            case DAGU_ADC5_ROLE_CHG: ++chg; break;
            case DAGU_ADC5_ROLE_WIFI: ++wifi; break;
            default: ++none; break;
        }

        /* (pmic, reg) is the identity: 0x4D really is used by both PM8150 and PM8150L. */
        for (UINT32 other = index + 1u; other < DAGU_ADC5_CHANNEL_COUNT; ++other) {
            DaguAdc5ChannelDesc peer{};
            CHECK(dagu_adc5_channel_at(other, &peer));
            CHECK((peer.pmic != desc.pmic) || (peer.reg != desc.reg));
        }
    }

    CHECK(perPmic[0] == 3u && perPmic[1] == 3u && perPmic[2] == 3u);
    CHECK(skin == 1u && quiet == 1u && die == 3u && chg == 1u && wifi == 1u && none == 2u);

    /* The exact layout, PM8150 then PM8150B then PM8150L, by register address. */
    const UINT32 expectedPmic[9] = { 0u, 0u, 0u, 1u, 1u, 1u, 2u, 2u, 2u };
    const UINT8 expectedReg[9] = { 0x06u, 0x4Du, 0x4Eu, 0x06u, 0x09u, 0x4Fu, 0x06u, 0x4Du, 0x52u };
    for (UINT32 index = 0u; index < DAGU_ADC5_CHANNEL_COUNT; ++index) {
        DaguAdc5ChannelDesc desc{};
        CHECK(dagu_adc5_channel_at(index, &desc));
        CHECK(desc.pmic == expectedPmic[index]);
        CHECK(desc.reg == expectedReg[index]);
    }

    /* Wave 2-r3: the one WIFI role is channel 7 -- PM8150L 0x4D `pm8150l_4d_therm`, the DT's
     * `wifi_therm` (thermal-sensors = <adc-tm5 0x4D>). It is an NTC like before; only the role
     * changed, and no other channel may carry WIFI. */
    CHECK(DAGU_ADC5_ROLE_WIFI == 5);
    CHECK(DAGU_ADC5_ROLE_WIFI != DAGU_ADC5_ROLE_NONE);
    DaguAdc5ChannelDesc wifiDesc{};
    CHECK(dagu_adc5_channel_at(7u, &wifiDesc));
    CHECK(wifiDesc.pmic == DAGU_ADC5_PMIC_8150L);
    CHECK(wifiDesc.reg == 0x4Du);
    CHECK(wifiDesc.kind == DAGU_ADC5_KIND_NTC);
    CHECK(wifiDesc.role == DAGU_ADC5_ROLE_WIFI);
    CHECK(wifiDesc.name != nullptr && wifiDesc.name[0] == 'p');
    for (UINT32 index = 0u; index < DAGU_ADC5_CHANNEL_COUNT; ++index) {
        DaguAdc5ChannelDesc desc{};
        CHECK(dagu_adc5_channel_at(index, &desc));
        CHECK(index == 7u ? (desc.role == DAGU_ADC5_ROLE_WIFI)
                          : (desc.role != DAGU_ADC5_ROLE_WIFI));
    }
    /* PM8150L 0x52 keeps the name `wifi_therm` in the vADC DT label but is NOT the role: the
     * thermal zone `wifi_therm` is wired to 0x4D, so the role follows the zone. */
    DaguAdc5ChannelDesc peer52{};
    CHECK(dagu_adc5_channel_at(8u, &peer52));
    CHECK(peer52.role == DAGU_ADC5_ROLE_NONE);
}

/* 7. Decode dispatch: error code first, then the kind's gain. */
static void test_decode(VOID)
{
    INT32 value = 0;

    /* die 0x06: 25 C through the 1:1 gain (9191 codes -> 596301 uV -> 25.000 C). */
    CHECK(dagu_adc5_decode(DAGU_ADC5_KIND_DIE, 0x23E7u, &value));
    CHECK(value == 25000);

    /* Half scale through both gains: 937500 uV is 195.6 C on a die and 143.1 C on the charger. */
    CHECK(dagu_adc5_decode(DAGU_ADC5_KIND_DIE, 14450u, &value));
    CHECK(value == 195600);
    CHECK(dagu_adc5_decode(DAGU_ADC5_KIND_CHG, 14450u, &value));
    CHECK(value == 143125);

    /* NTC: must agree with the table helper for the same code, and pin the interpolation. */
    CHECK(dagu_adc5_decode(DAGU_ADC5_KIND_NTC, 0x03E8u, &value));
    CHECK(value == dagu_adc5_ntc_milli_c(dagu_adc5_code_to_uv(0x03E8u)));
    CHECK(value == 113401); /* 64878 uV between 110000 (71.0 kOhm) and 115000 */
    CHECK(value > 100000);  /* a low voltage is a hot NTC */

    /* The error code is refused and leaves the caller's value untouched. */
    value = 1234;
    CHECK(!dagu_adc5_decode(DAGU_ADC5_KIND_DIE, 0x8000u, &value));
    CHECK(value == 1234);
    CHECK(!dagu_adc5_decode(DAGU_ADC5_KIND_NTC, 0x8000u, &value));
    CHECK(value == 1234);

    /* A NULL out and an unknown kind are both refused. */
    CHECK(!dagu_adc5_decode(DAGU_ADC5_KIND_DIE, 0x1000u, nullptr));
    CHECK(!dagu_adc5_decode((DaguAdc5Kind)7, 0x1000u, &value));
    CHECK(value == 1234);
}

/* 8. The plausibility window and the role fold. */
static void test_summary(VOID)
{
    CHECK(DAGU_ADC5_MILLI_C_MIN == -40000);
    CHECK(DAGU_ADC5_MILLI_C_MAX == 125000);
    CHECK(dagu_adc5_plausible(-40000));
    CHECK(dagu_adc5_plausible(125000));
    CHECK(dagu_adc5_plausible(0));
    CHECK(!dagu_adc5_plausible(-40001));
    CHECK(!dagu_adc5_plausible(125001));

    INT32 milliC[DAGU_ADC5_CHANNEL_COUNT];
    BOOL valid[DAGU_ADC5_CHANNEL_COUNT];
    for (UINT32 index = 0u; index < DAGU_ADC5_CHANNEL_COUNT; ++index) {
        milliC[index] = 0;
        valid[index] = TRUE;
    }
    /* 0..2 PM8150 (die, skin, quiet), 3..5 PM8150B (die, chg, conn), 6..8 PM8150L. */
    milliC[0] = 40000;
    milliC[1] = 32000;
    milliC[2] = 31000;
    milliC[3] = 44000;
    milliC[4] = 37000;
    milliC[5] = 33000;
    milliC[6] = 42000;
    milliC[7] = 34000;
    milliC[8] = 35000;

    DaguAdc5Summary sum{};
    dagu_adc5_summarize(milliC, valid, &sum);
    CHECK(sum.round == 1u);
    CHECK(sum.valid);
    CHECK(sum.validCount == 9u);
    CHECK(sum.hasSkin && sum.skinMilliC == 32000);
    CHECK(sum.hasQuiet && sum.quietMilliC == 31000);
    CHECK(sum.hasChgTemp && sum.chgTempMilliC == 37000);
    CHECK(sum.hasWifi && sum.wifiMilliC == 34000); /* channel 7: PM8150L 0x4D */
    CHECK(sum.hasDie && sum.dieMilliC == 44000); /* hottest of 40000/44000/42000 */
    for (UINT32 index = 0u; index < DAGU_ADC5_CHANNEL_COUNT; ++index) {
        CHECK(sum.channelValid[index]);
        CHECK(sum.channelMilliC[index] == milliC[index]);
    }

    /* A round with one role only: the other flags stay independent (no zero is published). */
    for (UINT32 index = 0u; index < DAGU_ADC5_CHANNEL_COUNT; ++index) {
        valid[index] = FALSE;
    }
    valid[2] = TRUE;
    milliC[2] = 33500;
    dagu_adc5_summarize(milliC, valid, &sum);
    CHECK(sum.round == 2u);
    CHECK(sum.valid && sum.validCount == 1u);
    CHECK(sum.hasQuiet && sum.quietMilliC == 33500);
    CHECK(!sum.hasSkin && !sum.hasDie && !sum.hasChgTemp && !sum.hasWifi);
    CHECK(sum.skinMilliC == 0 && sum.dieMilliC == 0 && sum.chgTempMilliC == 0 &&
          sum.wifiMilliC == 0);

    /* WIFI role alone: channel 7 is folded, channel 8 (PM8150L 0x52, ROLE_NONE) is not -- the
     * role, not the PMIC, decides what is published. */
    for (UINT32 index = 0u; index < DAGU_ADC5_CHANNEL_COUNT; ++index) {
        valid[index] = FALSE;
    }
    valid[7] = TRUE;
    milliC[7] = 27500;
    valid[8] = TRUE;
    milliC[8] = 55500;
    dagu_adc5_summarize(milliC, valid, &sum);
    CHECK(sum.round == 3u);
    CHECK(sum.valid && sum.validCount == 2u);
    CHECK(sum.hasWifi && sum.wifiMilliC == 27500);
    CHECK(!sum.hasSkin && !sum.hasQuiet && !sum.hasDie && !sum.hasChgTemp);
    CHECK(sum.skinMilliC == 0 && sum.quietMilliC == 0 && sum.dieMilliC == 0 &&
          sum.chgTempMilliC == 0);

    /* An implausible WIFI reading is dropped like every other role: no flag, no value. */
    milliC[7] = 130000; /* 130 C, one degree past the window */
    dagu_adc5_summarize(milliC, valid, &sum);
    CHECK(!sum.hasWifi && sum.wifiMilliC == 0);
    CHECK(sum.valid && sum.validCount == 1u); /* channel 8 still counted, still unpublished */
    milliC[7] = 125000; /* the inclusive hot edge is accepted */
    dagu_adc5_summarize(milliC, valid, &sum);
    CHECK(sum.hasWifi && sum.wifiMilliC == 125000);
    /* WIFI is independent of the die maximum: a hot WIFI channel never becomes dieMilliC. */
    CHECK(!sum.hasDie && sum.dieMilliC == 0);

    /* An out-of-window value is dropped, and dropping the only channel makes the round invalid. */
    for (UINT32 index = 0u; index < DAGU_ADC5_CHANNEL_COUNT; ++index) {
        valid[index] = FALSE;
    }
    valid[2] = TRUE;
    milliC[2] = 200000; /* ~200 C: a bus/decode fault, not a temperature */
    dagu_adc5_summarize(milliC, valid, &sum);
    CHECK(!sum.valid && sum.validCount == 0u && !sum.hasQuiet);
    milliC[1] = -50000; /* below the window on the cold side */
    valid[1] = TRUE;
    dagu_adc5_summarize(milliC, valid, &sum);
    CHECK(!sum.valid && !sum.hasSkin);

    /* NULL inputs still advance the round and zero the payload; a NULL out is ignored. */
    const UINT32 advanced = sum.round;
    dagu_adc5_summarize(nullptr, valid, &sum);
    CHECK(sum.round == advanced + 1u && !sum.valid);
    dagu_adc5_summarize(milliC, nullptr, &sum);
    CHECK(sum.round == advanced + 2u && !sum.valid);
    dagu_adc5_summarize(milliC, valid, nullptr); /* must not crash */

    /* Reset clears the round counter as well as the payload. */
    dagu_adc5_summary_reset(&sum);
    CHECK(sum.round == 0u && !sum.valid && sum.validCount == 0u);
    CHECK(sum.channelMilliC[0] == 0 && !sum.channelValid[0]);
    CHECK(!sum.hasWifi && sum.wifiMilliC == 0);

    /* A zeroed summary (the collector's .bss instance) is already the reset state. */
    DaguAdc5Summary zero{};
    CHECK(!zero.hasWifi && zero.wifiMilliC == 0);
}

int main(VOID)
{
    test_platformFacts();
    test_words();
    test_codeToMicroVolt();
    test_gainChannels();
    test_ntc();
    test_channels();
    test_decode();
    test_summary();
    std::printf("sensors_adc5_test: %d passed, %d failed\n", gPass, gFail);
    return gFail == 0 ? 0 : 1;
}

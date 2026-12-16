/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for package/Buttons (Xiaomi Pad 5 Pro 12.4 "dagu", SM8250-AC).
 *
 * No IOKit, no kernel, no device. Exercises every constant, bitmask, decoder, GPIO pad inspector,
 * and 3-sample debounce state machine in package/Buttons/DaguButtonsCore.h, plus end-to-end fake
 * SPMI v5 arbiter sequences linked directly against the real package/_Qcom/spmi/DaguSpmiV5.cpp
 * shared bus (the exact observer path DaguButtonsRuntime.cpp runs over on the device):
 *
 *   1. constants: PPIDs (0x008 PON, 0x0C5 GPIO6) cross-checked with daguSpmiV5Ppid(), peripheral
 *      register offsets, PMIC GPIO type/subtype/enable/direction/pull constants, PON/GPIO6 input
 *      bits, HID Consumer Report ID 2 bitmasks & descriptor contract (Menu/Power/Vol+/Vol-), and
 *      sampling/debounce/error-budget invariants.
 *   2. decode & HID Consumer Report ID 2 encoding: all 8 canonical button combinations, active-high
 *      PON vs active-low GPIO6 polarity, exhaustive 65,536-pair (pon, gpio6) sweep proving high
 *      noise bits are ignored, DAGU_BTN_MENU is never synthesized, and 2-byte Report ID 2 payloads
 *      match DaguHidInput::buttonSendLocked().
 *   3. PMIC GPIO6 direction & pull decoders: LV/MV 2-bit bits 1:0 vs legacy 3-bit bits 6:4 across
 *      exhaustive 0..255 inputs and contrasting mode words, plus 3-bit pull extraction.
 *   4. debounce state machine: idle -> press -> hold -> release for every single key, saturation
 *      of `seen` under long holds, simultaneous key chords (Power+Vol+, Power+Vol-, Vol++Vol-,
 *      all 3), staggered human chords, and direct key-to-key transitions.
 *   5. bounce filtering & error restart: 1-tick/2-tick press and release glitches, continuous
 *      alternating chatter, hold-phase dropouts, rapid candidate switching, and
 *      dagu_buttons_debounce_restart() preserving stable/candidate while forcing a full 3-sample
 *      agreement after any bus read error.
 *   6. end-to-end fake SPMI v5 sequences: PPID->APID resolution (including EE0 tie-break), GPIO6
 *      boot self-test (valid LV/MV/legacy pads, pull warning, bad type/disabled/output/bus error
 *      refusals), scripted poll loops over normal reads, glitches, transient read failures (on PON
 *      and on GPIO6 separately), fatal 3-error bus death (all-clear report published while held or
 *      idle, -110 on timeout and -5 on FAILURE/DENIED/DROPPED), rapid state changes, and strict
 *      read-only observer enforcement (zero writes to "chnls").
 *
 * Build/run: package/Buttons/tests/run-host-tests.sh (compiled with -std=c++20 -Wall -Wextra
 * -Werror -fno-exceptions -fno-rtti -fsanitize=address,undefined). */
#include "types.h"
#include "DaguButtonsCore.h"
#include "soc/Qcom/spmi/DaguSpmiV5.h"

#include <cstdio>
#include <cstring>

namespace {

UINTN g_checks = 0U;
UINTN g_failures = 0U;

VOID checkCond(BOOL ok, const CHAR8 *file, INT32 line, const CHAR8 *expr)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        std::printf("FAIL %s:%d: %s\n", file, line, expr);
    }
}

VOID checkEqU64(UINT64 actual, UINT64 expected, const CHAR8 *file, INT32 line, const CHAR8 *expr)
{
    g_checks++;
    if (actual != expected) {
        g_failures++;
        std::printf("FAIL %s:%d: %s == 0x%llx (%llu), expected 0x%llx (%llu)\n", file, line, expr,
                    (unsigned long long)actual, (unsigned long long)actual,
                    (unsigned long long)expected, (unsigned long long)expected);
    }
}

VOID checkEqI32(INT32 actual, INT32 expected, const CHAR8 *file, INT32 line, const CHAR8 *expr)
{
    g_checks++;
    if (actual != expected) {
        g_failures++;
        std::printf("FAIL %s:%d: %s == %d, expected %d\n", file, line, expr, (int)actual,
                    (int)expected);
    }
}

#define CHECK(cond) checkCond((cond) ? true : false, __FILE__, __LINE__, #cond)
#define CHECK_EQ_U(actual, expected) \
    checkEqU64((UINT64)(actual), (UINT64)(expected), __FILE__, __LINE__, #actual)
#define CHECK_EQ_I(actual, expected) \
    checkEqI32((INT32)(actual), (INT32)(expected), __FILE__, __LINE__, #actual)

#define SECTION(name) std::printf("-- buttons: %s\n", name)

/* ============================================================================================
 * HID Consumer Report ID 2 framing contract (matches package/Touch/DaguHidInput.cpp)
 *
 * Descriptor excerpt (Consumer collection, Report ID 2):
 *   0x85 0x02  Report ID (2)
 *   0x05 0x0C  Usage Page (Consumer)
 *   0x09 0x40  Usage (Menu)              -> bit 0 (DAGU_BTN_MENU, never generated)
 *   0x09 0x30  Usage (Power)             -> bit 1 (DAGU_BTN_POWER)
 *   0x09 0xE9  Usage (Volume Increment)  -> bit 2 (DAGU_BTN_VOLUME_UP)
 *   0x09 0xEA  Usage (Volume Decrement)  -> bit 3 (DAGU_BTN_VOLUME_DOWN)
 *   0x15 0x00  Logical Minimum (0)
 *   0x25 0x01  Logical Maximum (1)
 *   0x75 0x01  Report Size (1)
 *   0x95 0x04  Report Count (4)
 *   0x81 0x02  Input (Data,Var,Abs)
 *   0x75 0x04  Report Size (4)
 *   0x95 0x01  Report Count (1)
 *   0x81 0x03  Input (Const,Var,Abs)     -> 4-bit padding, always 0
 * ============================================================================================ */

constexpr UINT8 kHidKeyboardReportId = 1U;  /* unused by physical keys; DaguHidInput collection 1 */
constexpr UINT8 kHidDigitizerReportId = 3U; /* unused by physical keys; 10-finger touch collection */
constexpr UINT8 kHidConsumerReportId = 2U;
constexpr UINT8 kHidUsagePageConsumer = 0x0CU;
constexpr UINT8 kHidUsageMenu = 0x40U;
constexpr UINT8 kHidUsagePower = 0x30U;
constexpr UINT8 kHidUsageVolumeUp = 0xE9U;
constexpr UINT8 kHidUsageVolumeDown = 0xEAU;
constexpr UINT32 kPhysicalKeysMask =
    DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP | DAGU_BTN_VOLUME_DOWN;

struct HidConsumerReport {
    UINT8 reportId;
    UINT8 buttons;
};

HidConsumerReport encodeConsumerReport(UINT32 mask)
{
    HidConsumerReport report;
    report.reportId = kHidConsumerReportId;
    report.buttons = (UINT8)(mask & DAGU_BTN_MASK);
    return report;
}

/* ============================================================================================
 * 1. Register addresses, PPIDs, bitmasks, HID Consumer contract, and sampling constants
 * ============================================================================================ */

VOID testConstants(VOID)
{
    SECTION("constants, PPIDs, register offsets, bitmasks, HID report contract");

    /* PPIDs match SPMI v5 (sid << 8) | (periph_addr >> 8):
     *   PM8150 PON:   SID 0, peripheral 0x0800 -> PPID 0x008
     *   PM8150 GPIO6: SID 0, pinctrl@0xC000, 1-based pad 6 -> 0xC500 -> PPID 0x0C5 */
    CHECK_EQ_U(DAGU_PMIC_PON_PPID, 0x008U);
    CHECK_EQ_U(DAGU_PMIC_GPIO6_PPID, 0x0C5U);
    CHECK_EQ_U(DAGU_PMIC_PON_PPID, daguSpmiV5Ppid(0U, 0x0800U));
    CHECK_EQ_U(DAGU_PMIC_GPIO6_PPID, daguSpmiV5Ppid(0U, 0xC500U));
    CHECK((DAGU_PMIC_PON_PPID & ~DAGU_SPMI_V5_PPID_MASK) == 0U);
    CHECK((DAGU_PMIC_GPIO6_PPID & ~DAGU_SPMI_V5_PPID_MASK) == 0U);
    CHECK(DAGU_PMIC_PON_PPID != DAGU_PMIC_GPIO6_PPID);

    /* Peripheral register offsets (all within one 256-byte SPMI peripheral). */
    CHECK_EQ_U(DAGU_PON_RT_STS, 0x10U);
    CHECK_EQ_U(DAGU_GPIO_RT_STS, 0x10U);
    CHECK_EQ_U(DAGU_GPIO_TYPE, 0x04U);
    CHECK_EQ_U(DAGU_GPIO_SUBTYPE, 0x05U);
    CHECK_EQ_U(DAGU_GPIO_MODE_CTL, 0x40U);
    CHECK_EQ_U(DAGU_GPIO_DIG_PULL_CTL, 0x42U);
    CHECK_EQ_U(DAGU_GPIO_EN_CTL, 0x46U);
    CHECK(DAGU_PON_RT_STS < DAGU_SPMI_V5_PERIPH_BYTES);
    CHECK(DAGU_GPIO_RT_STS < DAGU_SPMI_V5_PERIPH_BYTES);
    CHECK(DAGU_GPIO_EN_CTL < DAGU_SPMI_V5_PERIPH_BYTES);

    /* PMIC GPIO type / subtype / enable / mode / pull constants (pinctrl-spmi-gpio.c). */
    CHECK_EQ_U(DAGU_GPIO_TYPE_GPIO, 0x10U);
    CHECK_EQ_U(DAGU_GPIO_SUBTYPE_LV, 0x10U);
    CHECK_EQ_U(DAGU_GPIO_SUBTYPE_MV, 0x11U);
    CHECK_EQ_U(DAGU_GPIO_EN_ENABLED, 0x80U);
    CHECK_EQ_U(DAGU_GPIO_LV_MODE_DIR_MASK, 0x03U);
    CHECK_EQ_U(DAGU_GPIO_MODE_DIR_SHIFT, 4U);
    CHECK_EQ_U(DAGU_GPIO_MODE_DIR_MASK, 0x07U);
    CHECK_EQ_U(DAGU_GPIO_MODE_DIGITAL_INPUT, 0U);
    CHECK_EQ_U(DAGU_GPIO_PULL_UP_30UA, 0U);
    CHECK_EQ_U(DAGU_GPIO_PULL_DOWN_10UA, 4U);
    CHECK_EQ_U(DAGU_GPIO_PULL_DISABLE, 5U);

    /* Raw register input bits. */
    CHECK_EQ_U(DAGU_PON_KPDPWR, 1U << 0);
    CHECK_EQ_U(DAGU_PON_RESIN, 1U << 1);
    CHECK_EQ_U(DAGU_PON_KPDPWR & DAGU_PON_RESIN, 0U);
    CHECK_EQ_U(DAGU_GPIO6_IN, 1U << 0);

    /* Consumer Report ID 2 button bit positions and disjointness. */
    CHECK_EQ_U(DAGU_BTN_MENU, 1U << 0);
    CHECK_EQ_U(DAGU_BTN_POWER, 1U << 1);
    CHECK_EQ_U(DAGU_BTN_VOLUME_UP, 1U << 2);
    CHECK_EQ_U(DAGU_BTN_VOLUME_DOWN, 1U << 3);
    CHECK_EQ_U(DAGU_BTN_MASK, 0x0FU);
    CHECK_EQ_U(DAGU_BTN_MENU | DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP | DAGU_BTN_VOLUME_DOWN,
               DAGU_BTN_MASK);
    CHECK_EQ_U(DAGU_BTN_MENU & DAGU_BTN_POWER, 0U);
    CHECK_EQ_U(DAGU_BTN_MENU & DAGU_BTN_VOLUME_UP, 0U);
    CHECK_EQ_U(DAGU_BTN_MENU & DAGU_BTN_VOLUME_DOWN, 0U);
    CHECK_EQ_U(DAGU_BTN_POWER & DAGU_BTN_VOLUME_UP, 0U);
    CHECK_EQ_U(DAGU_BTN_POWER & DAGU_BTN_VOLUME_DOWN, 0U);
    CHECK_EQ_U(DAGU_BTN_VOLUME_UP & DAGU_BTN_VOLUME_DOWN, 0U);
    CHECK_EQ_U(kPhysicalKeysMask, 0x0EU);
    CHECK_EQ_U(kPhysicalKeysMask & DAGU_BTN_MENU, 0U);

    /* Pin Consumer usage ordering against the descriptor bytes documented in DaguButtonsCore.h
     * and implemented in DaguHidInput.cpp: bit 0=0x40, bit 1=0x30, bit 2=0xE9, bit 3=0xEA. */
    const UINT8 kConsumerDescriptor[] = {
        0x85U, kHidConsumerReportId,
        0x05U, kHidUsagePageConsumer,
        0x09U, kHidUsageMenu,
        0x09U, kHidUsagePower,
        0x09U, kHidUsageVolumeUp,
        0x09U, kHidUsageVolumeDown,
        0x15U, 0x00U, 0x25U, 0x01U,
        0x75U, 0x01U, 0x95U, 0x04U, 0x81U, 0x02U,
        0x75U, 0x04U, 0x95U, 0x01U, 0x81U, 0x03U,
    };
    CHECK_EQ_U(kConsumerDescriptor[1], 2U);
    CHECK_EQ_U(kConsumerDescriptor[3], 0x0CU);
    CHECK_EQ_U(kConsumerDescriptor[5], 0x40U);  /* bit 0: DAGU_BTN_MENU */
    CHECK_EQ_U(kConsumerDescriptor[7], 0x30U);  /* bit 1: DAGU_BTN_POWER */
    CHECK_EQ_U(kConsumerDescriptor[9], 0xE9U);  /* bit 2: DAGU_BTN_VOLUME_UP */
    CHECK_EQ_U(kConsumerDescriptor[11], 0xEAU); /* bit 3: DAGU_BTN_VOLUME_DOWN */
    CHECK_EQ_U(kConsumerDescriptor[19], 4U);    /* 4 one-bit fields -> DAGU_BTN_MASK == 0x0F */
    CHECK(kHidConsumerReportId != kHidKeyboardReportId);
    CHECK(kHidConsumerReportId != kHidDigitizerReportId);
    CHECK_EQ_U(sizeof(HidConsumerReport), 2U);

    /* Sampling / debounce timing and read-error budget.
     * Three equal samples 10 ms apart span (3 - 1) * 10 = 20 ms of agreement, which exceeds both
     * the PON hardware debounce (15.625 ms) and the Volume+ GPIO DT debounce (15 ms). */
    CHECK_EQ_U(DAGU_BUTTONS_POLL_MS, 10U);
    CHECK_EQ_U(DAGU_BUTTONS_SAMPLES, 3U);
    CHECK_EQ_U(DAGU_BUTTONS_MAX_READ_ERRORS, 3U);
    const UINT32 agreementMs = (DAGU_BUTTONS_SAMPLES - 1U) * DAGU_BUTTONS_POLL_MS;
    CHECK_EQ_U(agreementMs, 20U);
    CHECK(agreementMs > 16U); /* strictly above 15.625 ms PON debounce and 15 ms GPIO6 debounce */
}

/* ============================================================================================
 * 2. Register decode truth table, exhaustive 65,536-pair sweep, and HID Consumer report encode
 * ============================================================================================ */

VOID testDecodeAndHidReport(VOID)
{
    SECTION("dagu_buttons_decode truth table, exhaustive 65536-pair sweep, HID report encoding");

    /* All 8 canonical register pairs (PON active-high bits 0..1; GPIO6 active-low bit 0). */
    struct DecodeCase {
        UINT8 pon;
        UINT8 gpio6;
        UINT32 expectedMask;
        UINT8 expectedReportByte;
    };
    const DecodeCase cases[] = {
        {0x00U, 0x01U, 0U, 0x00U},
        {DAGU_PON_KPDPWR, 0x01U, DAGU_BTN_POWER, 0x02U},
        {DAGU_PON_RESIN, 0x01U, DAGU_BTN_VOLUME_DOWN, 0x08U},
        {0x00U, 0x00U, DAGU_BTN_VOLUME_UP, 0x04U},
        {DAGU_PON_KPDPWR, 0x00U, DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP, 0x06U},
        {DAGU_PON_KPDPWR | DAGU_PON_RESIN, 0x01U, DAGU_BTN_POWER | DAGU_BTN_VOLUME_DOWN, 0x0AU},
        {DAGU_PON_RESIN, 0x00U, DAGU_BTN_VOLUME_UP | DAGU_BTN_VOLUME_DOWN, 0x0CU},
        {DAGU_PON_KPDPWR | DAGU_PON_RESIN, 0x00U,
         DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP | DAGU_BTN_VOLUME_DOWN, 0x0EU},
    };

    for (UINTN i = 0U; i < ARRAY_SIZE(cases); i++) {
        const UINT32 decoded = dagu_buttons_decode(cases[i].pon, cases[i].gpio6);
        CHECK_EQ_U(decoded, cases[i].expectedMask);
        CHECK_EQ_U(decoded & DAGU_BTN_MENU, 0U);
        CHECK_EQ_U(decoded & ~DAGU_BTN_MASK, 0U);

        const HidConsumerReport rep = encodeConsumerReport(decoded);
        CHECK_EQ_U(rep.reportId, kHidConsumerReportId);
        CHECK_EQ_U(rep.buttons, cases[i].expectedReportByte);
        CHECK_EQ_U(rep.buttons & 0xF0U, 0U);
    }

    /* High/unused status bits in PON_RT_STS (bits 7:2) and GPIO_RT_STS (bits 7:1) must not affect
     * the decoded key mask. */
    CHECK_EQ_U(dagu_buttons_decode(0xFCU, 0xFFU), 0U);
    CHECK_EQ_U(dagu_buttons_decode(0xFDU, 0xFFU), DAGU_BTN_POWER);
    CHECK_EQ_U(dagu_buttons_decode(0xFEU, 0xFFU), DAGU_BTN_VOLUME_DOWN);
    CHECK_EQ_U(dagu_buttons_decode(0xFCU, 0xFEU), DAGU_BTN_VOLUME_UP);
    CHECK_EQ_U(dagu_buttons_decode(0xFFU, 0xFEU), kPhysicalKeysMask);

    /* HID Report ID 2 masking drops out-of-range upper bits just as DaguHidInput::buttonSendLocked
     * does (`mask & DAGU_BTN_MASK`). */
    CHECK_EQ_U(encodeConsumerReport(0xFFFF0002U).buttons, DAGU_BTN_POWER);
    CHECK_EQ_U(encodeConsumerReport(0xFFFFFFFFU).buttons, DAGU_BTN_MASK);
    CHECK_EQ_U(encodeConsumerReport(0x000000F0U).buttons, 0U);

    /* Exhaustive sweep over all 256 * 256 = 65,536 raw register byte pairs. */
    UINT32 histogram[16] = {0U};
    BOOL allMatch = true;
    BOOL menuNeverSet = true;
    BOOL upperNeverSet = true;
    for (UINT32 pon = 0U; pon < 256U; pon++) {
        for (UINT32 gpio = 0U; gpio < 256U; gpio++) {
            const UINT32 got = dagu_buttons_decode((UINT8)pon, (UINT8)gpio);
            const UINT32 want = (((pon & 0x01U) != 0U) ? DAGU_BTN_POWER : 0U) |
                                (((pon & 0x02U) != 0U) ? DAGU_BTN_VOLUME_DOWN : 0U) |
                                (((gpio & 0x01U) == 0U) ? DAGU_BTN_VOLUME_UP : 0U);
            if (got != want) {
                allMatch = false;
            }
            if ((got & DAGU_BTN_MENU) != 0U) {
                menuNeverSet = false;
            }
            if ((got & ~DAGU_BTN_MASK) != 0U) {
                upperNeverSet = false;
            }
            if (got < 16U) {
                histogram[got]++;
            }
        }
    }
    CHECK(allMatch);
    CHECK(menuNeverSet);
    CHECK(upperNeverSet);

    /* Exactly the 8 even masks (0x0, 0x2, 0x4, 0x6, 0x8, 0xA, 0xC, 0xE) appear 8192 times each;
     * every odd mask (bit 0 = DAGU_BTN_MENU set) appears 0 times. */
    for (UINT32 mask = 0U; mask < 16U; mask++) {
        const UINT32 expectedCount = ((mask & DAGU_BTN_MENU) == 0U) ? 8192U : 0U;
        CHECK_EQ_U(histogram[mask], expectedCount);
    }
}

/* ============================================================================================
 * 3. PMIC GPIO6 direction (LV/MV vs legacy subtype) and pull decoders
 * ============================================================================================ */

VOID testGpioDirectionAndPull(VOID)
{
    SECTION("dagu_buttons_gpio_direction and dagu_buttons_gpio_pull");

    /* LV (0x10) and MV (0x11) pads keep a 2-bit direction in bits 1:0. */
    const UINT8 lvMvSubtypes[] = {DAGU_GPIO_SUBTYPE_LV, DAGU_GPIO_SUBTYPE_MV};
    for (UINTN s = 0U; s < ARRAY_SIZE(lvMvSubtypes); s++) {
        const UINT8 sub = lvMvSubtypes[s];
        CHECK_EQ_U(dagu_buttons_gpio_direction(sub, 0x00U), DAGU_GPIO_MODE_DIGITAL_INPUT);
        CHECK_EQ_U(dagu_buttons_gpio_direction(sub, 0xFCU), DAGU_GPIO_MODE_DIGITAL_INPUT);
        CHECK_EQ_U(dagu_buttons_gpio_direction(sub, 0x01U), 1U);
        CHECK_EQ_U(dagu_buttons_gpio_direction(sub, 0xFDU), 1U);
        CHECK_EQ_U(dagu_buttons_gpio_direction(sub, 0x02U), 2U);
        CHECK_EQ_U(dagu_buttons_gpio_direction(sub, 0xFEU), 2U);
        CHECK_EQ_U(dagu_buttons_gpio_direction(sub, 0x03U), 3U);
        CHECK_EQ_U(dagu_buttons_gpio_direction(sub, 0xFFU), 3U);

        BOOL exhaustiveOk = true;
        for (UINT32 mode = 0U; mode < 256U; mode++) {
            if (dagu_buttons_gpio_direction(sub, (UINT8)mode) != (mode & 0x03U)) {
                exhaustiveOk = false;
            }
        }
        CHECK(exhaustiveOk);
    }

    /* Non-LV/MV subtypes keep a 3-bit direction in bits 6:4 (bit 7 and bits 3:0 ignored). */
    const UINT8 legacySubtypes[] = {0x00U, 0x01U, 0x05U, 0x0FU, 0x12U, 0xFFU};
    for (UINTN s = 0U; s < ARRAY_SIZE(legacySubtypes); s++) {
        const UINT8 sub = legacySubtypes[s];
        for (UINT32 dir = 0U; dir < 8U; dir++) {
            const UINT8 bare = (UINT8)(dir << 4);
            const UINT8 noisy = (UINT8)(0x8FU | (dir << 4));
            CHECK_EQ_U(dagu_buttons_gpio_direction(sub, bare), dir);
            CHECK_EQ_U(dagu_buttons_gpio_direction(sub, noisy), dir);
        }

        BOOL exhaustiveOk = true;
        for (UINT32 mode = 0U; mode < 256U; mode++) {
            if (dagu_buttons_gpio_direction(sub, (UINT8)mode) != ((mode >> 4) & 0x07U)) {
                exhaustiveOk = false;
            }
        }
        CHECK(exhaustiveOk);
    }

    /* Contrasting cases: same mode_ctl byte means input on LV/MV and output on legacy (and vice
     * versa). */
    CHECK_EQ_U(dagu_buttons_gpio_direction(DAGU_GPIO_SUBTYPE_LV, 0x10U),
               DAGU_GPIO_MODE_DIGITAL_INPUT);
    CHECK_EQ_U(dagu_buttons_gpio_direction(0x01U, 0x10U), 1U);
    CHECK_EQ_U(dagu_buttons_gpio_direction(DAGU_GPIO_SUBTYPE_MV, 0x01U), 1U);
    CHECK_EQ_U(dagu_buttons_gpio_direction(0x01U, 0x01U), DAGU_GPIO_MODE_DIGITAL_INPUT);

    /* Pull field: low 3 bits (bits 7:3 masked off). */
    CHECK_EQ_U(dagu_buttons_gpio_pull(0x00U), DAGU_GPIO_PULL_UP_30UA);
    CHECK_EQ_U(dagu_buttons_gpio_pull(0xF8U), DAGU_GPIO_PULL_UP_30UA);
    CHECK_EQ_U(dagu_buttons_gpio_pull(0x04U), DAGU_GPIO_PULL_DOWN_10UA);
    CHECK_EQ_U(dagu_buttons_gpio_pull(0xFCU), DAGU_GPIO_PULL_DOWN_10UA);
    CHECK_EQ_U(dagu_buttons_gpio_pull(0x05U), DAGU_GPIO_PULL_DISABLE);
    CHECK_EQ_U(dagu_buttons_gpio_pull(0xFDU), DAGU_GPIO_PULL_DISABLE);

    BOOL pullExhaustiveOk = true;
    for (UINT32 pull = 0U; pull < 256U; pull++) {
        if (dagu_buttons_gpio_pull((UINT8)pull) != (pull & 0x07U)) {
            pullExhaustiveOk = false;
        }
    }
    CHECK(pullExhaustiveOk);
}

/* ============================================================================================
 * 4. Debounce state machine: idle -> press -> hold -> release, single keys & simultaneous combos
 * ============================================================================================ */

VOID testDebounceStateMachine(VOID)
{
    SECTION("debounce state machine: idle -> press -> hold -> release & combos");

    struct DaguButtonsDebounce db;
    /* Dirty pre-fill to prove init zeroes every field. */
    db.stable = 0xAAU;
    db.candidate = 0xBBU;
    db.seen = 0xCCU;
    dagu_buttons_debounce_init(&db);
    CHECK_EQ_U(db.stable, 0U);
    CHECK_EQ_U(db.candidate, 0U);
    CHECK_EQ_U(db.seen, 0U);

    /* Idle stability: repeated 0 samples never fire an edge and cap `seen` at 3. */
    for (UINT32 tick = 1U; tick <= 20U; tick++) {
        CHECK_EQ_I(dagu_buttons_step(&db, 0U), 0);
        CHECK_EQ_U(db.stable, 0U);
        CHECK_EQ_U(db.candidate, 0U);
        const UINT32 wantSeen = (tick < DAGU_BUTTONS_SAMPLES) ? tick : DAGU_BUTTONS_SAMPLES;
        CHECK_EQ_U(db.seen, wantSeen);
    }

    /* Single-key full lifecycle (idle -> press -> hold -> release -> idle) for every physical key. */
    const UINT32 singleKeys[] = {DAGU_BTN_POWER, DAGU_BTN_VOLUME_UP, DAGU_BTN_VOLUME_DOWN};
    for (UINTN k = 0U; k < ARRAY_SIZE(singleKeys); k++) {
        const UINT32 key = singleKeys[k];
        dagu_buttons_debounce_init(&db);

        /* Press: samples 1 and 2 accumulate without firing; sample 3 fires edge. */
        CHECK_EQ_I(dagu_buttons_step(&db, key), 0);
        CHECK_EQ_U(db.stable, 0U);
        CHECK_EQ_U(db.candidate, key);
        CHECK_EQ_U(db.seen, 1U);

        CHECK_EQ_I(dagu_buttons_step(&db, key), 0);
        CHECK_EQ_U(db.stable, 0U);
        CHECK_EQ_U(db.seen, 2U);

        CHECK_EQ_I(dagu_buttons_step(&db, key), 1);
        CHECK_EQ_U(db.stable, key);
        CHECK_EQ_U(db.candidate, key);
        CHECK_EQ_U(db.seen, DAGU_BUTTONS_SAMPLES);

        /* Hold: 1000 more identical samples produce zero edges and keep `seen` saturated at 3. */
        BOOL holdClean = true;
        for (UINT32 hold = 0U; hold < 1000U; hold++) {
            if (dagu_buttons_step(&db, key) != 0 || db.stable != key ||
                db.seen != DAGU_BUTTONS_SAMPLES) {
                holdClean = false;
            }
        }
        CHECK(holdClean);

        /* Release: samples 1 and 2 keep `stable == key`; sample 3 fires release edge to 0. */
        CHECK_EQ_I(dagu_buttons_step(&db, 0U), 0);
        CHECK_EQ_U(db.stable, key);
        CHECK_EQ_U(db.candidate, 0U);
        CHECK_EQ_U(db.seen, 1U);

        CHECK_EQ_I(dagu_buttons_step(&db, 0U), 0);
        CHECK_EQ_U(db.stable, key);
        CHECK_EQ_U(db.seen, 2U);

        CHECK_EQ_I(dagu_buttons_step(&db, 0U), 1);
        CHECK_EQ_U(db.stable, 0U);
        CHECK_EQ_U(db.seen, DAGU_BUTTONS_SAMPLES);

        /* Post-release idle: stays quiet. */
        CHECK_EQ_I(dagu_buttons_step(&db, 0U), 0);
        CHECK_EQ_U(db.stable, 0U);
    }

    /* Simultaneous key combos pressed and released in lockstep. */
    const UINT32 combos[] = {
        DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP,
        DAGU_BTN_POWER | DAGU_BTN_VOLUME_DOWN,
        DAGU_BTN_VOLUME_UP | DAGU_BTN_VOLUME_DOWN,
        DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP | DAGU_BTN_VOLUME_DOWN,
    };
    for (UINTN c = 0U; c < ARRAY_SIZE(combos); c++) {
        const UINT32 combo = combos[c];
        dagu_buttons_debounce_init(&db);
        CHECK_EQ_I(dagu_buttons_step(&db, combo), 0);
        CHECK_EQ_I(dagu_buttons_step(&db, combo), 0);
        CHECK_EQ_I(dagu_buttons_step(&db, combo), 1);
        CHECK_EQ_U(db.stable, combo);
        CHECK_EQ_I(dagu_buttons_step(&db, combo), 0);

        CHECK_EQ_I(dagu_buttons_step(&db, 0U), 0);
        CHECK_EQ_I(dagu_buttons_step(&db, 0U), 0);
        CHECK_EQ_I(dagu_buttons_step(&db, 0U), 1);
        CHECK_EQ_U(db.stable, 0U);
    }

    /* Staggered human chord: Power -> Power+Vol+ -> Power+Vol++Vol- -> Vol++Vol- -> Vol- -> 0. */
    const UINT32 chordStages[] = {
        DAGU_BTN_POWER,
        DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP,
        DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP | DAGU_BTN_VOLUME_DOWN,
        DAGU_BTN_VOLUME_UP | DAGU_BTN_VOLUME_DOWN,
        DAGU_BTN_VOLUME_DOWN,
        0U,
    };
    dagu_buttons_debounce_init(&db);
    UINT32 prevStable = 0U;
    for (UINTN i = 0U; i < ARRAY_SIZE(chordStages); i++) {
        const UINT32 next = chordStages[i];
        CHECK_EQ_I(dagu_buttons_step(&db, next), 0);
        CHECK_EQ_U(db.stable, prevStable);
        CHECK_EQ_I(dagu_buttons_step(&db, next), 0);
        CHECK_EQ_U(db.stable, prevStable);
        CHECK_EQ_I(dagu_buttons_step(&db, next), 1);
        CHECK_EQ_U(db.stable, next);
        CHECK_EQ_I(dagu_buttons_step(&db, next), 0);
        prevStable = next;
    }

    /* Direct key-to-key transition without an intermediate idle state. */
    dagu_buttons_debounce_init(&db);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 0);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 0);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 1);
    CHECK_EQ_U(db.stable, DAGU_BTN_POWER);

    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_VOLUME_UP), 0);
    CHECK_EQ_U(db.stable, DAGU_BTN_POWER);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_VOLUME_UP), 0);
    CHECK_EQ_U(db.stable, DAGU_BTN_POWER);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_VOLUME_UP), 1);
    CHECK_EQ_U(db.stable, DAGU_BTN_VOLUME_UP);
}

/* ============================================================================================
 * 5. Bounce filtering, chatter rejection, and dagu_buttons_debounce_restart() error semantics
 * ============================================================================================ */

VOID testBounceAndRestart(VOID)
{
    SECTION("bounce filtering, chatter rejection, and debounce restart on read error");

    struct DaguButtonsDebounce db;

    /* 1-sample and 2-sample press glitches from idle must never fire. */
    dagu_buttons_debounce_init(&db);
    const UINT32 pressGlitches[] = {
        0U, DAGU_BTN_POWER, 0U, 0U, 0U,
        DAGU_BTN_POWER, DAGU_BTN_POWER, 0U, 0U, 0U,
        DAGU_BTN_VOLUME_UP, DAGU_BTN_VOLUME_UP, 0U,
        DAGU_BTN_VOLUME_DOWN, DAGU_BTN_VOLUME_DOWN, 0U,
        DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP, DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP, 0U,
    };
    for (UINTN i = 0U; i < ARRAY_SIZE(pressGlitches); i++) {
        CHECK_EQ_I(dagu_buttons_step(&db, pressGlitches[i]), 0);
        CHECK_EQ_U(db.stable, 0U);
    }

    /* Continuous 1-on/1-off and 2-on/1-off contact bounce never settles. */
    dagu_buttons_debounce_init(&db);
    BOOL chatterQuiet = true;
    for (UINT32 i = 0U; i < 60U; i++) {
        const UINT32 sample = ((i % 2U) == 0U) ? DAGU_BTN_VOLUME_UP : 0U;
        if (dagu_buttons_step(&db, sample) != 0 || db.stable != 0U) {
            chatterQuiet = false;
        }
    }
    CHECK(chatterQuiet);

    dagu_buttons_debounce_init(&db);
    chatterQuiet = true;
    for (UINT32 i = 0U; i < 60U; i++) {
        const UINT32 sample = ((i % 3U) != 2U) ? DAGU_BTN_VOLUME_DOWN : 0U;
        if (dagu_buttons_step(&db, sample) != 0 || db.stable != 0U) {
            chatterQuiet = false;
        }
    }
    CHECK(chatterQuiet);

    /* Rapid candidate switching (2 samples each of different masks) never fires. */
    dagu_buttons_debounce_init(&db);
    const UINT32 rapidSwitch[] = {
        DAGU_BTN_POWER, DAGU_BTN_POWER,
        DAGU_BTN_VOLUME_UP, DAGU_BTN_VOLUME_UP,
        DAGU_BTN_VOLUME_DOWN, DAGU_BTN_VOLUME_DOWN,
        DAGU_BTN_POWER | DAGU_BTN_VOLUME_DOWN, DAGU_BTN_POWER | DAGU_BTN_VOLUME_DOWN,
        0U, 0U,
    };
    for (UINTN i = 0U; i < ARRAY_SIZE(rapidSwitch); i++) {
        CHECK_EQ_I(dagu_buttons_step(&db, rapidSwitch[i]), 0);
        CHECK_EQ_U(db.stable, 0U);
    }

    /* Bounce chatter followed by a real press fires on the exact 3rd consecutive press sample. */
    dagu_buttons_debounce_init(&db);
    const UINT32 bounceThenSettle[] = {
        DAGU_BTN_POWER, 0U, DAGU_BTN_POWER, DAGU_BTN_POWER, 0U,
        DAGU_BTN_POWER, DAGU_BTN_POWER, DAGU_BTN_POWER,
    };
    for (UINTN i = 0U; i < ARRAY_SIZE(bounceThenSettle); i++) {
        const INT32 want = (i == ARRAY_SIZE(bounceThenSettle) - 1U) ? 1 : 0;
        CHECK_EQ_I(dagu_buttons_step(&db, bounceThenSettle[i]), want);
    }
    CHECK_EQ_U(db.stable, DAGU_BTN_POWER);

    /* Mid-hold 1-sample and 2-sample dropout glitches (or spurious extra-key glitches) must not
     * release or alter the held key. */
    const UINT32 holdGlitches[] = {
        0U, DAGU_BTN_POWER,
        0U, 0U, DAGU_BTN_POWER,
        DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP, DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP, DAGU_BTN_POWER,
        0U, 0U, DAGU_BTN_POWER,
    };
    for (UINTN i = 0U; i < ARRAY_SIZE(holdGlitches); i++) {
        CHECK_EQ_I(dagu_buttons_step(&db, holdGlitches[i]), 0);
        CHECK_EQ_U(db.stable, DAGU_BTN_POWER);
    }

    /* Restart semantics (bus read error):
     * Case A: 2 press samples + read error -> restart drops `seen` to 0 while keeping candidate
     * and stable, so resuming the same mask MUST require 3 fresh consecutive samples! */
    dagu_buttons_debounce_init(&db);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 0);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 0);
    CHECK_EQ_U(db.candidate, DAGU_BTN_POWER);
    CHECK_EQ_U(db.seen, 2U);

    dagu_buttons_debounce_restart(&db);
    CHECK_EQ_U(db.stable, 0U);
    CHECK_EQ_U(db.candidate, DAGU_BTN_POWER);
    CHECK_EQ_U(db.seen, 0U);

    /* Idempotent repeated restarts keep stable/candidate intact and seen == 0. */
    dagu_buttons_debounce_restart(&db);
    CHECK_EQ_U(db.stable, 0U);
    CHECK_EQ_U(db.candidate, DAGU_BTN_POWER);
    CHECK_EQ_U(db.seen, 0U);

    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 0);
    CHECK_EQ_U(db.seen, 1U);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 0);
    CHECK_EQ_U(db.seen, 2U);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 1);
    CHECK_EQ_U(db.stable, DAGU_BTN_POWER);
    CHECK_EQ_U(db.seen, 3U);

    /* Case B: restart while key is already stable/held must NOT re-emit a duplicate press event
     * once 3 good samples arrive. */
    dagu_buttons_debounce_restart(&db);
    CHECK_EQ_U(db.stable, DAGU_BTN_POWER);
    CHECK_EQ_U(db.candidate, DAGU_BTN_POWER);
    CHECK_EQ_U(db.seen, 0U);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 0);
    CHECK_EQ_U(db.seen, 1U);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 0);
    CHECK_EQ_U(db.seen, 2U);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 0);
    CHECK_EQ_U(db.seen, 3U);
    CHECK_EQ_U(db.stable, DAGU_BTN_POWER);

    /* Case C: restart 2 samples into a release forces 3 fresh release samples before releasing. */
    CHECK_EQ_I(dagu_buttons_step(&db, 0U), 0);
    CHECK_EQ_I(dagu_buttons_step(&db, 0U), 0);
    CHECK_EQ_U(db.stable, DAGU_BTN_POWER);
    CHECK_EQ_U(db.candidate, 0U);
    CHECK_EQ_U(db.seen, 2U);

    dagu_buttons_debounce_restart(&db);
    CHECK_EQ_U(db.stable, DAGU_BTN_POWER);
    CHECK_EQ_U(db.seen, 0U);
    CHECK_EQ_I(dagu_buttons_step(&db, 0U), 0);
    CHECK_EQ_U(db.stable, DAGU_BTN_POWER);
    CHECK_EQ_I(dagu_buttons_step(&db, 0U), 0);
    CHECK_EQ_U(db.stable, DAGU_BTN_POWER);
    CHECK_EQ_I(dagu_buttons_step(&db, 0U), 1);
    CHECK_EQ_U(db.stable, 0U);

    /* Case D: restart after 2 samples of key A, followed by key B -> takes 3 samples of key B. */
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 0);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_POWER), 0);
    dagu_buttons_debounce_restart(&db);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_VOLUME_UP), 0);
    CHECK_EQ_U(db.candidate, DAGU_BTN_VOLUME_UP);
    CHECK_EQ_U(db.seen, 1U);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_VOLUME_UP), 0);
    CHECK_EQ_I(dagu_buttons_step(&db, DAGU_BTN_VOLUME_UP), 1);
    CHECK_EQ_U(db.stable, DAGU_BTN_VOLUME_UP);
}

/* ============================================================================================
 * 6. Fake SPMI v5 arbiter + runtime sequence tests over real DaguSpmiV5.cpp
 * ============================================================================================ */

enum FakeSpmiErrorKind : UINT32 {
    kSpmiErrNone = 0U,
    kSpmiErrTimeout = 1U,
    kSpmiErrFailure = 2U,
    kSpmiErrDenied = 3U,
    kSpmiErrDropped = 4U,
};

struct FakeObsChannel {
    UINT32 cmd;
    UINT32 status;
    UINT32 rdata0;
    UINT32 rdata1;
};

struct FakeSpmiArbiter {
    UINT32 version;
    UINT32 apidCount;
    UINT32 apidMap[DAGU_SPMI_V5_MAX_APIDS];
    UINT32 ownership[DAGU_SPMI_V5_MAX_APIDS];
    FakeObsChannel obs[DAGU_SPMI_V5_MAX_APIDS];
    UINT8 regs[DAGU_SPMI_V5_MAX_APIDS][DAGU_SPMI_V5_PERIPH_BYTES];

    ADDRESS coreBase;
    ADDRESS cnfgBase;
    ADDRESS obsBase;
    ADDRESS chnlsBase;

    /* Per-APID injected next-transaction error (auto-clears after 1 command unless sticky). */
    FakeSpmiErrorKind nextErr[DAGU_SPMI_V5_MAX_APIDS];
    BOOL stickyErr[DAGU_SPMI_V5_MAX_APIDS];

    UINT32 obsTransactions;
    UINT32 chnlAccesses;
    UINT32 strayAccesses;
    UINT32 lockCount;
    UINT32 unlockCount;
};

FakeSpmiArbiter g_spmi;

VOID fakeSpmiReset(VOID)
{
    std::memset(&g_spmi, 0, sizeof(g_spmi));
    g_spmi.version = DAGU_SPMI_V5_VERSION_V5_MIN; /* 0x50000000 */
    g_spmi.apidCount = DAGU_SPMI_V5_MAX_APIDS;
    g_spmi.coreBase = (ADDRESS)0x10000000ULL;
    g_spmi.cnfgBase = (ADDRESS)0x20000000ULL;
    g_spmi.obsBase = (ADDRESS)0x30000000ULL;
    g_spmi.chnlsBase = (ADDRESS)0x40000000ULL;
}

VOID fakeSpmiMapApid(UINT32 apid, UINT32 ppid, UINT32 ownerEe)
{
    if (apid >= DAGU_SPMI_V5_MAX_APIDS) {
        return;
    }
    g_spmi.apidMap[apid] = (ppid & DAGU_SPMI_V5_PPID_MASK) << DAGU_SPMI_V5_PPID_SHIFT;
    g_spmi.ownership[apid] = ownerEe & DAGU_SPMI_V5_OWNER_EE_MASK;
}

VOID fakeSpmiSetReg(UINT32 apid, UINT8 offset, UINT8 value)
{
    if (apid < DAGU_SPMI_V5_MAX_APIDS) {
        g_spmi.regs[apid][offset] = value;
    }
}

VOID fakeSpmiInjectOnce(UINT32 apid, FakeSpmiErrorKind kind)
{
    if (apid < DAGU_SPMI_V5_MAX_APIDS) {
        g_spmi.nextErr[apid] = kind;
        g_spmi.stickyErr[apid] = false;
    }
}

VOID fakeSpmiInjectSticky(UINT32 apid, FakeSpmiErrorKind kind)
{
    if (apid < DAGU_SPMI_V5_MAX_APIDS) {
        g_spmi.nextErr[apid] = kind;
        g_spmi.stickyErr[apid] = true;
    }
}

VOID fakeSpmiClearInject(UINT32 apid)
{
    if (apid < DAGU_SPMI_V5_MAX_APIDS) {
        g_spmi.nextErr[apid] = kSpmiErrNone;
        g_spmi.stickyErr[apid] = false;
    }
}

UINT32 fakeSpmiRead32(VOID *ctx, ADDRESS addr)
{
    FakeSpmiArbiter *f = (FakeSpmiArbiter *)ctx;
    if (addr >= f->coreBase && addr < f->coreBase + DAGU_SPMI_V5_CORE_BYTES) {
        const UINT32 off = (UINT32)(addr - f->coreBase);
        if (off == DAGU_SPMI_V5_REG_VERSION) {
            return f->version;
        }
        if (off == DAGU_SPMI_V5_REG_APID_CNT) {
            return f->apidCount;
        }
        if (off >= DAGU_SPMI_V5_APID_MAP_BASE &&
            ((off - DAGU_SPMI_V5_APID_MAP_BASE) % DAGU_SPMI_V5_APID_MAP_STRIDE) == 0U) {
            const UINT32 apid = (off - DAGU_SPMI_V5_APID_MAP_BASE) / DAGU_SPMI_V5_APID_MAP_STRIDE;
            if (apid < DAGU_SPMI_V5_MAX_APIDS) {
                return f->apidMap[apid];
            }
        }
        return 0U;
    }
    if (addr >= f->cnfgBase && addr < f->cnfgBase + DAGU_SPMI_V5_CNFG_BYTES) {
        const UINT32 off = (UINT32)(addr - f->cnfgBase);
        if (off >= DAGU_SPMI_V5_OWNERSHIP_BASE &&
            ((off - DAGU_SPMI_V5_OWNERSHIP_BASE) % DAGU_SPMI_V5_APID_MAP_STRIDE) == 0U) {
            const UINT32 apid =
                (off - DAGU_SPMI_V5_OWNERSHIP_BASE) / DAGU_SPMI_V5_APID_MAP_STRIDE;
            if (apid < DAGU_SPMI_V5_MAX_APIDS) {
                return f->ownership[apid];
            }
        }
        return 0U;
    }
    if (addr >= f->obsBase && addr < f->obsBase + DAGU_SPMI_V5_OBSRVR_BYTES) {
        const UINT32 off = (UINT32)(addr - f->obsBase);
        const UINT32 apid = (off % DAGU_SPMI_V5_OBS_EE_STRIDE) / DAGU_SPMI_V5_OBS_STRIDE;
        const UINT32 reg = off % DAGU_SPMI_V5_OBS_STRIDE;
        if (apid < DAGU_SPMI_V5_MAX_APIDS) {
            if (reg == DAGU_SPMI_V5_REG_CMD) return f->obs[apid].cmd;
            if (reg == DAGU_SPMI_V5_REG_STATUS) return f->obs[apid].status;
            if (reg == DAGU_SPMI_V5_REG_RDATA0) return f->obs[apid].rdata0;
            if (reg == DAGU_SPMI_V5_REG_RDATA1) return f->obs[apid].rdata1;
        }
        return 0U;
    }
    if (addr >= f->chnlsBase && addr < f->chnlsBase + DAGU_SPMI_V5_CHNLS_BYTES) {
        f->chnlAccesses++;
        return 0U;
    }
    f->strayAccesses++;
    return 0U;
}

VOID fakeSpmiWrite32(VOID *ctx, ADDRESS addr, UINT32 value)
{
    FakeSpmiArbiter *f = (FakeSpmiArbiter *)ctx;
    if (addr >= f->obsBase && addr < f->obsBase + DAGU_SPMI_V5_OBSRVR_BYTES) {
        const UINT32 off = (UINT32)(addr - f->obsBase);
        const UINT32 apid = (off % DAGU_SPMI_V5_OBS_EE_STRIDE) / DAGU_SPMI_V5_OBS_STRIDE;
        const UINT32 reg = off % DAGU_SPMI_V5_OBS_STRIDE;
        if (apid < DAGU_SPMI_V5_MAX_APIDS && reg == DAGU_SPMI_V5_REG_CMD) {
            f->obsTransactions++;
            f->obs[apid].cmd = value;
            const UINT32 regOff = (value >> DAGU_SPMI_V5_CMD_ADDR_SHIFT) & DAGU_SPMI_V5_CMD_ADDR_MASK;
            const UINT32 count = (value & DAGU_SPMI_V5_CMD_BC_MASK) + 1U;

            FakeSpmiErrorKind err = f->nextErr[apid];
            if (!f->stickyErr[apid]) {
                f->nextErr[apid] = kSpmiErrNone;
            }
            if (err == kSpmiErrTimeout) {
                f->obs[apid].status = 0U; /* DONE never set -> timeout */
                f->obs[apid].rdata0 = 0U;
                f->obs[apid].rdata1 = 0U;
                return;
            }
            if (err == kSpmiErrFailure) {
                f->obs[apid].status = DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_FAILURE;
                f->obs[apid].rdata0 = 0U;
                return;
            }
            if (err == kSpmiErrDenied) {
                f->obs[apid].status = DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_DENIED;
                f->obs[apid].rdata0 = 0U;
                return;
            }
            if (err == kSpmiErrDropped) {
                f->obs[apid].status = DAGU_SPMI_V5_STATUS_DONE | DAGU_SPMI_V5_STATUS_DROPPED;
                f->obs[apid].rdata0 = 0U;
                return;
            }

            UINT32 d0 = 0U;
            UINT32 d1 = 0U;
            for (UINT32 b = 0U; b < count; b++) {
                const UINT8 byte = f->regs[apid][(regOff + b) & 0xFFU];
                if (b < 4U) {
                    d0 |= ((UINT32)byte) << (b * 8U);
                } else {
                    d1 |= ((UINT32)byte) << ((b - 4U) * 8U);
                }
            }
            f->obs[apid].rdata0 = d0;
            f->obs[apid].rdata1 = d1;
            f->obs[apid].status = DAGU_SPMI_V5_STATUS_DONE;
            return;
        }
        return;
    }
    if (addr >= f->chnlsBase && addr < f->chnlsBase + DAGU_SPMI_V5_CHNLS_BYTES) {
        f->chnlAccesses++;
        return;
    }
    f->strayAccesses++;
}

VOID fakeSpmiDelay(VOID *, UINT32) {}
VOID fakeSpmiFence(VOID *) {}
VOID fakeSpmiLock(VOID *ctx) { ((FakeSpmiArbiter *)ctx)->lockCount++; }
VOID fakeSpmiUnlock(VOID *ctx) { ((FakeSpmiArbiter *)ctx)->unlockCount++; }

BOOL bindFakeSharedBus(VOID)
{
    DaguSpmiV5Bus bus;
    daguSpmiV5BusReset(&bus);
    bus.core = g_spmi.coreBase;
    bus.cnfg = g_spmi.cnfgBase;
    bus.obsrvr = g_spmi.obsBase;
    bus.chnls = g_spmi.chnlsBase;
    bus.ee = DAGU_SPMI_V5_EE_AP;
    bus.maxPolls = 4U; /* fast timeout in tests */
    bus.read32 = fakeSpmiRead32;
    bus.write32 = fakeSpmiWrite32;
    bus.udelay = fakeSpmiDelay;
    bus.fence = fakeSpmiFence;
    bus.lock = fakeSpmiLock;
    bus.unlock = fakeSpmiUnlock;
    bus.context = &g_spmi;
    return daguSpmiV5SharedBindHost(&bus);
}

/* Exact errno mapping of DaguButtonsRuntime.cpp::read8(). */
INT32 runtimeRead8(UINT32 apid, UINT8 address, UINT8 &value)
{
    DaguSpmiV5Bus *bus = daguSpmiV5SharedBus();
    if (bus == NULL) {
        return -5;
    }
    if (!daguSpmiV5ReadByte(bus, apid, (UINT32)address, &value)) {
        return (bus->lastError == DAGU_SPMI_V5_ERR_TIMEOUT) ? -110 : -5;
    }
    return 0;
}

/* Exact GPIO6 boot self-test sequence from DaguButtonsRuntime.cpp lines 149-185. */
struct Gpio6SelfTestResult {
    INT32 rc;
    BOOL pullWarning;
    UINT32 direction;
    UINT32 pullField;
};

Gpio6SelfTestResult runGpio6SelfTest(UINT32 gpioApid)
{
    Gpio6SelfTestResult out;
    std::memset(&out, 0, sizeof(out));

    UINT8 type = 0U, subtype = 0U, mode = 0U, pull = 0U, enable = 0U;
    INT32 result = runtimeRead8(gpioApid, DAGU_GPIO_TYPE, type);
    if (result == 0) result = runtimeRead8(gpioApid, DAGU_GPIO_SUBTYPE, subtype);
    if (result == 0) result = runtimeRead8(gpioApid, DAGU_GPIO_MODE_CTL, mode);
    if (result == 0) result = runtimeRead8(gpioApid, DAGU_GPIO_DIG_PULL_CTL, pull);
    if (result == 0) result = runtimeRead8(gpioApid, DAGU_GPIO_EN_CTL, enable);
    out.direction = dagu_buttons_gpio_direction(subtype, mode);
    out.pullField = dagu_buttons_gpio_pull(pull);
    if (result != 0) {
        out.rc = result;
        return out;
    }
    if (type != DAGU_GPIO_TYPE_GPIO) {
        out.rc = -22;
        return out;
    }
    if ((enable & DAGU_GPIO_EN_ENABLED) == 0U) {
        out.rc = -22;
        return out;
    }
    if (out.direction != DAGU_GPIO_MODE_DIGITAL_INPUT) {
        out.rc = -22;
        return out;
    }
    if (out.pullField != DAGU_GPIO_PULL_UP_30UA) {
        out.pullWarning = true;
    }
    out.rc = 0;
    return out;
}

/* Exact poll-loop driver model of DaguButtonsRuntime.cpp lines 188-229. */
constexpr UINTN kMaxRecordedReports = 64U;

struct PollHarness {
    UINT32 ponApid;
    UINT32 gpioApid;
    struct DaguButtonsDebounce debounce;
    UINT32 errors;
    UINT32 totalReadErrors;
    UINT32 settledChanges;
    BOOL stopped;
    INT32 stopError;
    HidConsumerReport reports[kMaxRecordedReports];
    UINTN reportCount;
};

VOID pollHarnessInit(PollHarness *h, UINT32 ponApid, UINT32 gpioApid)
{
    std::memset(h, 0, sizeof(*h));
    h->ponApid = ponApid;
    h->gpioApid = gpioApid;
    dagu_buttons_debounce_init(&h->debounce);
}

VOID pollHarnessPublish(PollHarness *h, UINT32 mask)
{
    if (h->reportCount < kMaxRecordedReports) {
        h->reports[h->reportCount++] = encodeConsumerReport(mask);
    }
}

VOID pollHarnessTick(PollHarness *h)
{
    if (h->stopped) {
        return;
    }
    UINT8 ponStatus = 0U, gpioStatus = 0U;
    INT32 result = runtimeRead8(h->ponApid, DAGU_PON_RT_STS, ponStatus);
    if (result == 0) {
        result = runtimeRead8(h->gpioApid, DAGU_GPIO_RT_STS, gpioStatus);
    }
    if (result != 0) {
        dagu_buttons_debounce_restart(&h->debounce);
        h->totalReadErrors++;
        if (++h->errors < DAGU_BUTTONS_MAX_READ_ERRORS) {
            return;
        }
        h->debounce.stable = 0U;
        h->debounce.candidate = 0U;
        pollHarnessPublish(h, 0U);
        h->stopped = true;
        h->stopError = result;
        return;
    }
    h->errors = 0U;

    const UINT32 mask = dagu_buttons_decode(ponStatus, gpioStatus);
    if (!dagu_buttons_step(&h->debounce, mask)) {
        return;
    }
    pollHarnessPublish(h, h->debounce.stable);
    h->settledChanges++;
}

VOID configureValidGpio6(UINT32 gpioApid, UINT8 subtype, UINT8 modeCtl, UINT8 pullCtl, UINT8 enCtl)
{
    fakeSpmiSetReg(gpioApid, DAGU_GPIO_TYPE, DAGU_GPIO_TYPE_GPIO);
    fakeSpmiSetReg(gpioApid, DAGU_GPIO_SUBTYPE, subtype);
    fakeSpmiSetReg(gpioApid, DAGU_GPIO_MODE_CTL, modeCtl);
    fakeSpmiSetReg(gpioApid, DAGU_GPIO_DIG_PULL_CTL, pullCtl);
    fakeSpmiSetReg(gpioApid, DAGU_GPIO_EN_CTL, enCtl);
}

VOID testFakeSpmiResolveAndSelfTest(VOID)
{
    SECTION("fake SPMI v5: PPID->APID resolution (EE0 tie-break) and GPIO6 boot self-test");

    constexpr UINT32 kPonApid = 7U;
    constexpr UINT32 kGpioApidOtherEe = 41U;
    constexpr UINT32 kGpioApidAp = 119U;

    /* 0. Unbound / absent arbiter returns NULL and runtimeRead8 fails cleanly with -5. */
    daguSpmiV5SharedBindHostReset();
    CHECK(daguSpmiV5SharedBus() == NULL);
    CHECK(!daguSpmiV5SharedReady());
    {
        UINT8 val = 0xAAU;
        CHECK_EQ_I(runtimeRead8(kPonApid, DAGU_PON_RT_STS, val), -5);
        CHECK_EQ_U(val, 0xAAU);
    }

    /* 0b. Absent optional cnfg ownership table: first APID match wins, owner is UNKNOWN. */
    fakeSpmiReset();
    g_spmi.cnfgBase = (ADDRESS)0;
    fakeSpmiMapApid(kGpioApidOtherEe, DAGU_PMIC_GPIO6_PPID, 2U);
    fakeSpmiMapApid(kGpioApidAp, DAGU_PMIC_GPIO6_PPID, DAGU_SPMI_V5_OWNER_AP);
    CHECK(bindFakeSharedBus());
    {
        UINT32 apid = 0U, owner = 0U;
        CHECK(daguSpmiV5SharedFindApid(DAGU_PMIC_GPIO6_PPID, &apid, &owner));
        CHECK_EQ_U(apid, kGpioApidOtherEe);
        CHECK_EQ_U(owner, DAGU_SPMI_V5_OWNER_UNKNOWN);
    }
    daguSpmiV5SharedBindHostReset();

    /* 1. Missing PPIDs are cleanly reported as not found. */
    fakeSpmiReset();
    CHECK(bindFakeSharedBus());
    CHECK(daguSpmiV5SharedReady());
    CHECK_EQ_U(daguSpmiV5SharedVersion(), DAGU_SPMI_V5_VERSION_V5_MIN);
    CHECK_EQ_U(daguSpmiV5SharedApidCount(), DAGU_SPMI_V5_MAX_APIDS);
    {
        UINT32 apid = 999U, owner = 999U;
        CHECK(!daguSpmiV5SharedFindApid(DAGU_PMIC_PON_PPID, &apid, &owner));
        CHECK(!daguSpmiV5SharedFindApid(DAGU_PMIC_GPIO6_PPID, &apid, &owner));
    }
    daguSpmiV5SharedBindHostReset();

    /* 2. PON owned by EE 1 (AOP/RPM), GPIO6 duplicated on EE 2 and EE 0 -> EE 0 must win. */
    fakeSpmiReset();
    fakeSpmiMapApid(kPonApid, DAGU_PMIC_PON_PPID, 1U);
    fakeSpmiMapApid(kGpioApidOtherEe, DAGU_PMIC_GPIO6_PPID, 2U);
    fakeSpmiMapApid(kGpioApidAp, DAGU_PMIC_GPIO6_PPID, DAGU_SPMI_V5_OWNER_AP);
    CHECK(bindFakeSharedBus());
    {
        UINT32 ponApid = 0U, ponOwner = DAGU_SPMI_V5_OWNER_UNKNOWN;
        UINT32 gpioApid = 0U, gpioOwner = DAGU_SPMI_V5_OWNER_UNKNOWN;
        CHECK(daguSpmiV5SharedFindApid(DAGU_PMIC_PON_PPID, &ponApid, &ponOwner));
        CHECK_EQ_U(ponApid, kPonApid);
        CHECK_EQ_U(ponOwner, 1U);

        CHECK(daguSpmiV5SharedFindApid(DAGU_PMIC_GPIO6_PPID, &gpioApid, &gpioOwner));
        CHECK_EQ_U(gpioApid, kGpioApidAp);
        CHECK_EQ_U(gpioOwner, DAGU_SPMI_V5_OWNER_AP);
    }

    /* 3. GPIO6 boot self-test cases over real observer reads. */
    /* Valid LV pad: mode_ctl = 0x10 has bits 1:0 = 0 (digital input), pull = 30 uA up, enabled. */
    configureValidGpio6(kGpioApidAp, DAGU_GPIO_SUBTYPE_LV, 0x10U, DAGU_GPIO_PULL_UP_30UA,
                        DAGU_GPIO_EN_ENABLED);
    {
        const Gpio6SelfTestResult r = runGpio6SelfTest(kGpioApidAp);
        CHECK_EQ_I(r.rc, 0);
        CHECK(!r.pullWarning);
        CHECK_EQ_U(r.direction, DAGU_GPIO_MODE_DIGITAL_INPUT);
        CHECK_EQ_U(r.pullField, DAGU_GPIO_PULL_UP_30UA);
    }

    /* Valid MV pad with pull disabled: succeeds with float warning. */
    configureValidGpio6(kGpioApidAp, DAGU_GPIO_SUBTYPE_MV, 0x00U, DAGU_GPIO_PULL_DISABLE,
                        DAGU_GPIO_EN_ENABLED);
    {
        const Gpio6SelfTestResult r = runGpio6SelfTest(kGpioApidAp);
        CHECK_EQ_I(r.rc, 0);
        CHECK(r.pullWarning);
        CHECK_EQ_U(r.pullField, DAGU_GPIO_PULL_DISABLE);
    }

    /* Valid legacy pad: bits 6:4 == 0 even though bit 0 is set. */
    configureValidGpio6(kGpioApidAp, 0x01U, 0x01U, DAGU_GPIO_PULL_UP_30UA, DAGU_GPIO_EN_ENABLED);
    {
        const Gpio6SelfTestResult r = runGpio6SelfTest(kGpioApidAp);
        CHECK_EQ_I(r.rc, 0);
        CHECK(!r.pullWarning);
    }

    /* Wrong TYPE (not a PMIC GPIO) -> -22. */
    fakeSpmiSetReg(kGpioApidAp, DAGU_GPIO_TYPE, 0x09U);
    CHECK_EQ_I(runGpio6SelfTest(kGpioApidAp).rc, -22);

    /* Disabled pad (EN_CTL bit 7 clear) -> -22. */
    configureValidGpio6(kGpioApidAp, DAGU_GPIO_SUBTYPE_LV, 0x00U, DAGU_GPIO_PULL_UP_30UA, 0x7FU);
    CHECK_EQ_I(runGpio6SelfTest(kGpioApidAp).rc, -22);

    /* Output direction on LV pad (bits 1:0 = 1) -> -22. */
    configureValidGpio6(kGpioApidAp, DAGU_GPIO_SUBTYPE_LV, 0x01U, DAGU_GPIO_PULL_UP_30UA,
                        DAGU_GPIO_EN_ENABLED);
    CHECK_EQ_I(runGpio6SelfTest(kGpioApidAp).rc, -22);

    /* Output direction on legacy pad (bits 6:4 = 1) -> -22. */
    configureValidGpio6(kGpioApidAp, 0x01U, 0x10U, DAGU_GPIO_PULL_UP_30UA, DAGU_GPIO_EN_ENABLED);
    CHECK_EQ_I(runGpio6SelfTest(kGpioApidAp).rc, -22);

    /* Bus FAILURE during self-test -> -5; bus TIMEOUT -> -110. */
    configureValidGpio6(kGpioApidAp, DAGU_GPIO_SUBTYPE_LV, 0x00U, DAGU_GPIO_PULL_UP_30UA,
                        DAGU_GPIO_EN_ENABLED);
    fakeSpmiInjectOnce(kGpioApidAp, kSpmiErrFailure);
    CHECK_EQ_I(runGpio6SelfTest(kGpioApidAp).rc, -5);

    fakeSpmiInjectOnce(kGpioApidAp, kSpmiErrTimeout);
    CHECK_EQ_I(runGpio6SelfTest(kGpioApidAp).rc, -110);

    CHECK_EQ_U(g_spmi.chnlAccesses, 0U);
    CHECK_EQ_U(g_spmi.strayAccesses, 0U);
    CHECK_EQ_U(g_spmi.lockCount, g_spmi.unlockCount);
    daguSpmiV5SharedBindHostReset();
}

VOID testFakeSpmiPollSequences(VOID)
{
    SECTION("fake SPMI v5: poll sequences (normal, glitches, transient/fatal errors, rapid changes)");

    constexpr UINT32 kPonApid = 12U;
    constexpr UINT32 kGpioApid = 88U;

    fakeSpmiReset();
    fakeSpmiMapApid(kPonApid, DAGU_PMIC_PON_PPID, 1U);
    fakeSpmiMapApid(kGpioApid, DAGU_PMIC_GPIO6_PPID, DAGU_SPMI_V5_OWNER_AP);
    configureValidGpio6(kGpioApid, DAGU_GPIO_SUBTYPE_LV, 0x00U, DAGU_GPIO_PULL_UP_30UA,
                        DAGU_GPIO_EN_ENABLED);
    CHECK(bindFakeSharedBus());
    CHECK_EQ_I(runGpio6SelfTest(kGpioApid).rc, 0);

    auto setKeys = [&](UINT8 ponSts, UINT8 gpioSts) {
        fakeSpmiSetReg(kPonApid, DAGU_PON_RT_STS, ponSts);
        fakeSpmiSetReg(kGpioApid, DAGU_GPIO_RT_STS, gpioSts);
    };

    /* ---- Sequence A: normal single-key & combo timeline ---- */
    {
        PollHarness h;
        pollHarnessInit(&h, kPonApid, kGpioApid);

        struct Step {
            UINT8 pon;
            UINT8 gpio;
            UINT32 ticks;
        };
        const Step script[] = {
            {0x00U, 0x01U, 4U},                      /* idle */
            {DAGU_PON_KPDPWR, 0x01U, 5U},            /* Power press + hold */
            {0x00U, 0x01U, 4U},                      /* release */
            {0x00U, 0x00U, 4U},                      /* Vol+ press + hold */
            {DAGU_PON_KPDPWR, 0x00U, 4U},            /* add Power -> Power+Vol+ */
            {DAGU_PON_KPDPWR | DAGU_PON_RESIN, 0x00U, 3U}, /* add Vol- -> all 3 */
            {DAGU_PON_RESIN, 0x00U, 3U},             /* release Power -> Vol++Vol- */
            {0x00U, 0x01U, 3U},                      /* release all */
        };
        for (UINTN s = 0U; s < ARRAY_SIZE(script); s++) {
            setKeys(script[s].pon, script[s].gpio);
            for (UINT32 t = 0U; t < script[s].ticks; t++) {
                pollHarnessTick(&h);
            }
        }
        const UINT8 expectedReports[] = {
            DAGU_BTN_POWER,
            0U,
            DAGU_BTN_VOLUME_UP,
            DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP,
            DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP | DAGU_BTN_VOLUME_DOWN,
            DAGU_BTN_VOLUME_UP | DAGU_BTN_VOLUME_DOWN,
            0U,
        };
        CHECK(!h.stopped);
        CHECK_EQ_U(h.totalReadErrors, 0U);
        CHECK_EQ_U(h.reportCount, ARRAY_SIZE(expectedReports));
        CHECK_EQ_U(h.settledChanges, ARRAY_SIZE(expectedReports));
        for (UINTN i = 0U; i < ARRAY_SIZE(expectedReports) && i < h.reportCount; i++) {
            CHECK_EQ_U(h.reports[i].reportId, kHidConsumerReportId);
            CHECK_EQ_U(h.reports[i].buttons, expectedReports[i]);
        }
    }

    /* ---- Sequence B: glitches & noisy unrelated register bits ---- */
    {
        PollHarness h;
        pollHarnessInit(&h, kPonApid, kGpioApid);

        /* 2-tick PON spike + high noise bits -> zero reports. */
        setKeys(0xFDU, 0xFFU); /* Power + noise */
        pollHarnessTick(&h);
        pollHarnessTick(&h);
        setKeys(0xFCU, 0xFFU); /* idle + noise */
        pollHarnessTick(&h);
        CHECK_EQ_U(h.reportCount, 0U);

        /* 2-tick GPIO6 low spike -> zero reports. */
        setKeys(0xFCU, 0xFEU); /* Vol+ + noise */
        pollHarnessTick(&h);
        pollHarnessTick(&h);
        setKeys(0xFCU, 0xFFU);
        pollHarnessTick(&h);
        CHECK_EQ_U(h.reportCount, 0U);

        /* Real Vol+ press settles on 3rd tick, then survives 2-tick high dropout glitch. */
        setKeys(0xFCU, 0xFEU);
        pollHarnessTick(&h);
        pollHarnessTick(&h);
        CHECK_EQ_U(h.reportCount, 0U);
        pollHarnessTick(&h);
        CHECK_EQ_U(h.reportCount, 1U);
        CHECK_EQ_U(h.reports[0].buttons, DAGU_BTN_VOLUME_UP);

        setKeys(0xFCU, 0xFFU); /* 2-tick dropout */
        pollHarnessTick(&h);
        pollHarnessTick(&h);
        setKeys(0xFCU, 0xFEU); /* back down */
        pollHarnessTick(&h);
        CHECK_EQ_U(h.reportCount, 1U);
        CHECK_EQ_U(h.debounce.stable, DAGU_BTN_VOLUME_UP);
    }

    /* ---- Sequence C: transient read failures (PON & GPIO6) reset debounce, not fatal ---- */
    {
        PollHarness h;
        pollHarnessInit(&h, kPonApid, kGpioApid);

        /* 2 samples of Power press, then 1 FAILURE on GPIO6 read (PON read succeeded!):
         * must restart debounce so 2 subsequent good samples are STILL not enough. */
        setKeys(DAGU_PON_KPDPWR, 0x01U);
        pollHarnessTick(&h);
        pollHarnessTick(&h);
        CHECK_EQ_U(h.reportCount, 0U);

        fakeSpmiInjectOnce(kGpioApid, kSpmiErrFailure);
        pollHarnessTick(&h);
        CHECK(!h.stopped);
        CHECK_EQ_U(h.errors, 1U);
        CHECK_EQ_U(h.totalReadErrors, 1U);
        CHECK_EQ_U(h.debounce.seen, 0U);
        CHECK_EQ_U(h.reportCount, 0U);

        /* 2 good samples after the glitch -> still not settled; 3rd good sample settles! */
        pollHarnessTick(&h);
        CHECK_EQ_U(h.errors, 0U);
        CHECK_EQ_U(h.reportCount, 0U);
        pollHarnessTick(&h);
        CHECK_EQ_U(h.reportCount, 0U);
        pollHarnessTick(&h);
        CHECK_EQ_U(h.reportCount, 1U);
        CHECK_EQ_U(h.reports[0].buttons, DAGU_BTN_POWER);

        /* 2 consecutive errors (DENIED then DROPPED) while Power is held, followed by a good read,
         * then 2 more errors (TIMEOUT on PON, FAILURE on GPIO6), followed by a good read:
         * error counter resets on every good read, loop stays alive, held Power is preserved! */
        fakeSpmiInjectOnce(kPonApid, kSpmiErrDenied);
        pollHarnessTick(&h);
        fakeSpmiInjectOnce(kGpioApid, kSpmiErrDropped);
        pollHarnessTick(&h);
        CHECK(!h.stopped);
        CHECK_EQ_U(h.errors, 2U);
        CHECK_EQ_U(h.debounce.stable, DAGU_BTN_POWER);

        pollHarnessTick(&h); /* good read resets consecutive error counter */
        CHECK_EQ_U(h.errors, 0U);
        CHECK(!h.stopped);

        fakeSpmiInjectOnce(kPonApid, kSpmiErrTimeout);
        pollHarnessTick(&h);
        fakeSpmiInjectOnce(kGpioApid, kSpmiErrFailure);
        pollHarnessTick(&h);
        CHECK(!h.stopped);
        CHECK_EQ_U(h.errors, 2U);

        pollHarnessTick(&h);
        CHECK_EQ_U(h.errors, 0U);
        CHECK_EQ_U(h.totalReadErrors, 5U);
        CHECK_EQ_U(h.reportCount, 1U); /* no duplicate press and no spurious release */
        CHECK_EQ_U(h.debounce.stable, DAGU_BTN_POWER);
    }

    /* ---- Sequence D: fatal bus death (3 consecutive TIMEOUTs) while combo is held ---- */
    {
        PollHarness h;
        pollHarnessInit(&h, kPonApid, kGpioApid);

        setKeys(DAGU_PON_KPDPWR, 0x00U); /* Power + Vol+ */
        pollHarnessTick(&h);
        pollHarnessTick(&h);
        pollHarnessTick(&h);
        CHECK_EQ_U(h.reportCount, 1U);
        CHECK_EQ_U(h.reports[0].buttons, DAGU_BTN_POWER | DAGU_BTN_VOLUME_UP);

        fakeSpmiInjectSticky(kPonApid, kSpmiErrTimeout);
        pollHarnessTick(&h);
        CHECK(!h.stopped);
        pollHarnessTick(&h);
        CHECK(!h.stopped);
        pollHarnessTick(&h); /* 3rd consecutive error -> all-clear and stop */
        CHECK(h.stopped);
        CHECK_EQ_I(h.stopError, -110);
        CHECK_EQ_U(h.debounce.stable, 0U);
        CHECK_EQ_U(h.debounce.candidate, 0U);
        CHECK_EQ_U(h.reportCount, 2U);
        CHECK_EQ_U(h.reports[1].reportId, kHidConsumerReportId);
        CHECK_EQ_U(h.reports[1].buttons, 0U); /* explicit all-clear prevents stuck key */

        fakeSpmiClearInject(kPonApid);
    }

    /* ---- Sequence E: fatal bus death (3 consecutive FAILUREs) while idle still sends all-clear --- */
    {
        PollHarness h;
        pollHarnessInit(&h, kPonApid, kGpioApid);
        setKeys(0x00U, 0x01U);
        pollHarnessTick(&h);

        fakeSpmiInjectSticky(kGpioApid, kSpmiErrFailure);
        pollHarnessTick(&h);
        pollHarnessTick(&h);
        CHECK(!h.stopped);
        pollHarnessTick(&h);
        CHECK(h.stopped);
        CHECK_EQ_I(h.stopError, -5);
        CHECK_EQ_U(h.reportCount, 1U);
        CHECK_EQ_U(h.reports[0].reportId, kHidConsumerReportId);
        CHECK_EQ_U(h.reports[0].buttons, 0U);

        fakeSpmiClearInject(kGpioApid);
    }

    /* ---- Sequence F: rapid back-to-back taps at exact 3-sample cadence ---- */
    {
        PollHarness h;
        pollHarnessInit(&h, kPonApid, kGpioApid);

        for (UINT32 tap = 0U; tap < 4U; tap++) {
            setKeys(DAGU_PON_RESIN, 0x01U);
            pollHarnessTick(&h);
            pollHarnessTick(&h);
            pollHarnessTick(&h);
            setKeys(0x00U, 0x01U);
            pollHarnessTick(&h);
            pollHarnessTick(&h);
            pollHarnessTick(&h);
        }
        CHECK(!h.stopped);
        CHECK_EQ_U(h.reportCount, 8U);
        for (UINT32 i = 0U; i < 8U; i++) {
            const UINT8 want = ((i % 2U) == 0U) ? DAGU_BTN_VOLUME_DOWN : 0U;
            CHECK_EQ_U(h.reports[i].buttons, want);
        }
    }

    /* Read-only observer contract: zero chnls accesses, zero stray accesses, balanced locks. */
    CHECK(g_spmi.obsTransactions > 0U);
    CHECK_EQ_U(g_spmi.chnlAccesses, 0U);
    CHECK_EQ_U(g_spmi.strayAccesses, 0U);
    CHECK_EQ_U(g_spmi.lockCount, g_spmi.unlockCount);

    daguSpmiV5SharedBindHostReset();
}

} /* namespace */

int main(void)
{
    testConstants();
    testDecodeAndHidReport();
    testGpioDirectionAndPull();
    testDebounceStateMachine();
    testBounceAndRestart();
    testFakeSpmiResolveAndSelfTest();
    testFakeSpmiPollSequences();

    if (g_failures != 0U) {
        std::printf("buttons host tests: %llu failures of %llu checks\n",
                    (unsigned long long)g_failures, (unsigned long long)g_checks);
        return 1;
    }
    std::printf("buttons host tests: %llu checks, 0 failed\n", (unsigned long long)g_checks);
    return 0;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* S2-B PMIC thermal channels: the pure part of the PM8150/8150B/8150L `qcom,spmi-adc5` reader.
 *
 * Everything that has to be *right* about a PMIC ADC5 temperature -- which register block arms
 * a conversion, which status bits say "end of conversion", how a 16-bit ADC code becomes
 * microvolts, and how a 100k NTC voltage becomes milli-degree Celsius -- is decided here, in a
 * header with no IOKit, no SPMI access and no floating point. DaguAdc5.cpp owns the SPMI
 * transactions; the host test drives these same helpers with synthetic codes.
 *
 * Frozen hardware contract (S2-B, PM8150 family):
 *   - PPID 0x031 / 0x231 / 0x431 select the ADC5 peripheral of PM8150 / PM8150B / PM8150L;
 *   - one conversion is: read the 5-byte config block 0x42..0x46, put the channel in
 *     cfg[2] (0x44, CH_SEL_CTL), set cfg[4] bit 7 (0x46), write all five back, write
 *     0x47 = 0x80 to start, poll 0x08 until (status & 0x03) == 0x01, then read 0x50/0x51;
 *     code = data0 | (data1 << 8), and code 0x8000 is the peripheral's "no reading" answer;
 *   - full_scale_code_volt = 28900 (0x70E4) with Vref = 1875000 uV, so
 *     uV = code * 1875000 / 28900 in 64-bit arithmetic;
 *   - die temp (0x06) is 1:1: mC = uV / 2 - 273150;
 *   - chg temp (0x09) is 1:4 inverted: mC = 377500 - uV / 4;
 *   - the 100k NTC channels (0x4D/0x4E/0x4F/0x52) use the 34-point table below, descending in
 *     microvolts, with linear interpolation between points and clamping at both ends.
 *
 * The published slots (Wave 2-r3): skin, quiet, pmic_die, chg_temp and wifi. PM8150L 0x4D is the
 * DT's `wifi_therm` -- the one the thermal zones read as thermal-sensors = <adc-tm5 0x4D> (the
 * zone name wins over the vADC label `camera_flash_therm`) -- and is the only channel with role
 * DAGU_ADC5_ROLE_WIFI; the other four roles are unchanged. The channels with ROLE_NONE are still
 * polled and still counted in the summary, they are just published nowhere on their own.
 *
 * Nothing here writes a register: the collector passes these numbers to DaguAdc5.cpp, which is
 * the only place that talks to the arbiter, and it holds one driver-level lock across the whole
 * conversion (see DaguAdc5.h). A code of 0x8000 is an error, never "0 uV": decoding it would
 * report -273 C on a die channel and a clamped 125 C on an NTC, i.e. a plausible-looking
 * catastrophe. dagu_adc5_decode() refuses it.
 */
#ifndef DAGU_ADC5_CORE_H
#define DAGU_ADC5_CORE_H

#include "types.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

/* ---- the three PMICs and their ADC5 PPIDs --------------------------------- */

#define DAGU_ADC5_PMIC_COUNT ((UINT32)3u)
#define DAGU_ADC5_PMIC_8150 ((UINT32)0u)
#define DAGU_ADC5_PMIC_8150B ((UINT32)1u)
#define DAGU_ADC5_PMIC_8150L ((UINT32)2u)

#define DAGU_ADC5_PPID_PM8150 ((UINT32)0x031u)
#define DAGU_ADC5_PPID_PM8150B ((UINT32)0x231u)
#define DAGU_ADC5_PPID_PM8150L ((UINT32)0x431u)

/* PPID of every PMIC by index, and the short name a log line uses. Both are accessors rather
 * than file-scope arrays so a TU that only wants one of them does not carry the other. */
static inline UINT32 dagu_adc5_pmic_ppid(UINT32 pmic)
{
    switch (pmic) {
        case DAGU_ADC5_PMIC_8150: return DAGU_ADC5_PPID_PM8150;
        case DAGU_ADC5_PMIC_8150B: return DAGU_ADC5_PPID_PM8150B;
        case DAGU_ADC5_PMIC_8150L: return DAGU_ADC5_PPID_PM8150L;
        default: return 0u;
    }
}

static inline const CHAR8 *dagu_adc5_pmic_name(UINT32 pmic)
{
    switch (pmic) {
        case DAGU_ADC5_PMIC_8150: return "pm8150";
        case DAGU_ADC5_PMIC_8150B: return "pm8150b";
        case DAGU_ADC5_PMIC_8150L: return "pm8150l";
        default: return "?";
    }
}

/* ---- the conversion register block (frozen) ------------------------------- */

/* The five config bytes, read as a block and written back as a block. cfg[2] is
 * 0x42 + 2 = 0x44 (CH_SEL_CTL) and cfg[4] is 0x42 + 4 = 0x46, whose bit 7 the vendor driver
 * sets before every conversion. */
#define DAGU_ADC5_REG_CONFIG ((UINT32)0x42u)
#define DAGU_ADC5_CONFIG_BYTES ((UINT32)5u)
#define DAGU_ADC5_CONFIG_CH_INDEX ((UINT32)2u)
#define DAGU_ADC5_CONFIG_LAST_INDEX ((UINT32)4u)
#define DAGU_ADC5_CONFIG_ENABLE_BIT ((UINT8)0x80u)

#define DAGU_ADC5_REG_START ((UINT32)0x47u)
#define DAGU_ADC5_START_CMD ((UINT8)0x80u)
#define DAGU_ADC5_REG_STATUS ((UINT32)0x08u)
#define DAGU_ADC5_STATUS_MASK ((UINT32)0x03u)
#define DAGU_ADC5_STATUS_EOC ((UINT32)0x01u)
#define DAGU_ADC5_REG_DATA0 ((UINT32)0x50u)
#define DAGU_ADC5_REG_DATA1 ((UINT32)0x51u)

/* The peripheral's "conversion produced nothing usable" answer. */
#define DAGU_ADC5_CODE_ERROR ((UINT16)0x8000u)
/* Codes at or past the full-scale code are not a voltage; the vendor driver reads them as
 * zero, and so does dagu_adc5_code_to_uv(), which keeps the arithmetic in range. */
#define DAGU_ADC5_CODE_FULL_SCALE ((UINT32)0x7FFFu)

/* Poll budget for EOC: 100 reads with a 200 us pause between them is under 20 ms, which is
 * longer than any ADC5 conversion this board's PMICs run and far shorter than a hung poll. */
#define DAGU_ADC5_EOC_TRIES ((UINT32)100u)
#define DAGU_ADC5_EOC_DELAY_US ((UINT32)200u)

/* full_scale_code_volt = 28900 (0x70E4), Vref = 1.875 V. */
#define DAGU_ADC5_FULL_SCALE_CODE ((INT64)28900LL)
#define DAGU_ADC5_FULL_SCALE_CODE_HEX ((UINT32)0x70E4u)
#define DAGU_ADC5_VREF_UV ((INT64)1875000LL)

/* ---- per-word helpers ---------------------------------------------------- */

/* STATUS word: EOC is the two-bit field being exactly its 0x01 encoding. Any other value --
 * including 0x03 -- is "not done", because a bus that answers 0x03 has set a reserved bit and
 * must not be read as finished. */
static inline BOOL dagu_adc5_status_eoc(UINT32 status)
{
    return ((status & DAGU_ADC5_STATUS_MASK) == DAGU_ADC5_STATUS_EOC) ? TRUE : FALSE;
}

/* 0x8000 is the peripheral's error answer. Checked before any arithmetic by every caller. */
static inline BOOL dagu_adc5_code_is_error(UINT16 code)
{
    return (code == DAGU_ADC5_CODE_ERROR) ? TRUE : FALSE;
}

/* data0 | (data1 << 8), the little-endian pair at 0x50/0x51. */
static inline UINT16 dagu_adc5_join_code(UINT8 data0, UINT8 data1)
{
    return (UINT16)((UINT16)data0 | ((UINT16)data1 << 8));
}

/* The one write pattern in this driver, expressed as a pure function: put the channel where
 * the peripheral expects it and set the enable bit on the last config byte. Everything else in
 * the five-byte block is preserved byte for byte, which is why the collector reads it first
 * instead of synthesising a config word. */
static inline VOID dagu_adc5_arm_config(UINT8 *config, UINT8 channel)
{
    if (config == nullptr) {
        return;
    }
    config[DAGU_ADC5_CONFIG_CH_INDEX] = channel;
    config[DAGU_ADC5_CONFIG_LAST_INDEX] |= DAGU_ADC5_CONFIG_ENABLE_BIT;
}

/* ---- code -> microvolts, all in 64-bit ----------------------------------- */

/* uV = code * Vref / full_scale_code_volt. A code above 0x7FFF (0x8000 is the error answer,
 * anything higher is out of the 15-bit domain) is read as zero, exactly like the vendor
 * driver, so the multiply can never leave the INT64 range and a stray 16-bit garbage word
 * cannot manufacture a voltage. */
static inline INT64 dagu_adc5_code_to_uv(UINT16 code)
{
    INT64 value = (INT64)code;

    if ((UINT32)code > DAGU_ADC5_CODE_FULL_SCALE) {
        value = 0LL;
    }
    return (value * DAGU_ADC5_VREF_UV) / DAGU_ADC5_FULL_SCALE_CODE;
}

/* ---- the two 1:1 / 1:4 channels ----------------------------------------- */

/* PM8150/8150B/8150L die temperature (0x06): 1:1 gain against the 1.875 V reference. */
static inline INT32 dagu_adc5_die_temp_mc(INT64 microVolt)
{
    return (INT32)((microVolt / 2LL) - 273150LL);
}

/* PM8150B charger temperature (0x09): inverted 1:4 gain, 377500 mC at 0 uV. */
static inline INT32 dagu_adc5_chg_temp_mc(INT64 microVolt)
{
    return (INT32)(377500LL - (microVolt / 4LL));
}

/* ---- the 100k NTC table -------------------------------------------------- */

#define DAGU_ADC5_NTC_POINTS ((UINT32)34u)

/* Descending in microvolts, ascending in milli-degree Celsius. A colder NTC is a higher
 * voltage; the table is stored in the order the vendor's device tree lists it. */
typedef struct DaguAdc5NtcPoint {
    INT32 microVolt;
    INT32 milliCelsius;
} DaguAdc5NtcPoint;

static const DaguAdc5NtcPoint gDaguAdc5NtcTable[DAGU_ADC5_NTC_POINTS] = {
    { 1831000, -40000 }, { 1814000, -35000 }, { 1791000, -30000 }, { 1761000, -25000 },
    { 1723000, -20000 }, { 1675000, -15000 }, { 1616000, -10000 }, { 1545000, -5000 },
    { 1463000, 0 },      { 1370000, 5000 },   { 1268000, 10000 },  { 1160000, 15000 },
    { 1049000, 20000 },  { 937000, 25000 },   { 828000, 30000 },   { 726000, 35000 },
    { 630000, 40000 },   { 544000, 45000 },   { 467000, 50000 },   { 399000, 55000 },
    { 340000, 60000 },   { 290000, 65000 },   { 247000, 70000 },   { 209000, 75000 },
    { 179000, 80000 },   { 153000, 85000 },   { 130000, 90000 },   { 112000, 95000 },
    { 96000, 100000 },   { 82000, 105000 },   { 71000, 110000 },   { 62000, 115000 },
    { 53000, 120000 },   { 46000, 125000 },
};

/* Linear interpolation inside the table, clamped to the first/last point outside it. The span
 * of every segment is positive in microvolts, and the temperature delta is exactly +5000 mC per
 * step, so the division truncates a positive number and the result is monotonic in uV. */
static inline INT32 dagu_adc5_ntc_milli_c(INT64 microVolt)
{
    const UINT32 last = DAGU_ADC5_NTC_POINTS - 1u;

    if (microVolt >= (INT64)gDaguAdc5NtcTable[0].microVolt) {
        return gDaguAdc5NtcTable[0].milliCelsius;
    }
    if (microVolt <= (INT64)gDaguAdc5NtcTable[last].microVolt) {
        return gDaguAdc5NtcTable[last].milliCelsius;
    }

    for (UINT32 index = 0u; index < last; ++index) {
        const INT64 highUv = (INT64)gDaguAdc5NtcTable[index].microVolt;
        const INT64 lowUv = (INT64)gDaguAdc5NtcTable[index + 1u].microVolt;
        if ((microVolt <= highUv) && (microVolt >= lowUv)) {
            const INT64 span = highUv - lowUv;                       /* > 0 */
            const INT64 fromHigh = highUv - microVolt;               /* 0 .. span */
            const INT64 delta = (INT64)gDaguAdc5NtcTable[index + 1u].milliCelsius -
                                (INT64)gDaguAdc5NtcTable[index].milliCelsius; /* > 0 */
            return (INT32)((INT64)gDaguAdc5NtcTable[index].milliCelsius +
                           ((fromHigh * delta) / span));
        }
    }
    return gDaguAdc5NtcTable[last].milliCelsius;
}

/* ---- the 9 thermal channels --------------------------------------------- */

/* How one channel's microvolts become milli-degree Celsius. The die and charger channels also
 * differ in gain, which is why the kind is part of the channel's identity rather than a flag on
 * the call site. */
typedef enum DaguAdc5Kind {
    DAGU_ADC5_KIND_DIE = 0, /* 0x06 on any of the three PMICs, 1:1 */
    DAGU_ADC5_KIND_CHG = 1, /* 0x09 on PM8150B, inverted 1:4 */
    DAGU_ADC5_KIND_NTC = 2  /* 100k NTC, table lookup */
} DaguAdc5Kind;

/* The five HWMonitor slots the collector owns. A channel with no role is read and kept in the
 * summary but published nowhere on its own. */
typedef enum DaguAdc5Role {
    DAGU_ADC5_ROLE_NONE = 0,
    DAGU_ADC5_ROLE_SKIN = 1, /* sensor.adc.skin  */
    DAGU_ADC5_ROLE_QUIET = 2, /* sensor.adc.quiet */
    DAGU_ADC5_ROLE_DIE = 3,  /* sensor.adc.pmic_die (maximum of the three dies) */
    DAGU_ADC5_ROLE_CHG = 4,  /* sensor.adc.chg_temp */
    DAGU_ADC5_ROLE_WIFI = 5  /* sensor.adc.wifi: PM8150L 0x4D, the DT's `wifi_therm` */
} DaguAdc5Role;

typedef struct DaguAdc5ChannelDesc {
    UINT32 pmic; /* index into the PPID table above */
    UINT8 reg;   /* ADC5 register address that selects the channel */
    DaguAdc5Kind kind;
    DaguAdc5Role role;
    const CHAR8 *name; /* frozen DT/bench name; reg-based where the DT labels are swapped */
} DaguAdc5ChannelDesc;

#define DAGU_ADC5_CHANNEL_COUNT ((UINT32)9u)

/* Index order is fixed: the three PM8150 channels, then the three PM8150B ones, then PM8150L.
 * PM8150L's 0x4D/0x52 DT labels are swapped in this board's device tree, so the names here are
 * derived from `reg` and are what a bench log and the design doc both say. 0x4A (batt_therm) is
 * deliberately absent: it is owned by the charger and is not an AP thermal channel. */
static const DaguAdc5ChannelDesc gDaguAdc5Channels[DAGU_ADC5_CHANNEL_COUNT] = {
    { DAGU_ADC5_PMIC_8150, 0x06u, DAGU_ADC5_KIND_DIE, DAGU_ADC5_ROLE_DIE, "pm8150_die" },
    { DAGU_ADC5_PMIC_8150, 0x4Du, DAGU_ADC5_KIND_NTC, DAGU_ADC5_ROLE_SKIN, "skin_therm" },
    { DAGU_ADC5_PMIC_8150, 0x4Eu, DAGU_ADC5_KIND_NTC, DAGU_ADC5_ROLE_QUIET, "quiet_therm" },
    { DAGU_ADC5_PMIC_8150B, 0x06u, DAGU_ADC5_KIND_DIE, DAGU_ADC5_ROLE_DIE, "pm8150b_die" },
    { DAGU_ADC5_PMIC_8150B, 0x09u, DAGU_ADC5_KIND_CHG, DAGU_ADC5_ROLE_CHG, "chg_temp" },
    { DAGU_ADC5_PMIC_8150B, 0x4Fu, DAGU_ADC5_KIND_NTC, DAGU_ADC5_ROLE_NONE, "conn_therm" },
    { DAGU_ADC5_PMIC_8150L, 0x06u, DAGU_ADC5_KIND_DIE, DAGU_ADC5_ROLE_DIE, "pm8150l_die" },
    /* PM8150L 0x4D is the DT's `wifi_therm` (thermal-sensors = <adc-tm5 0x4d>, io-channels
     * <vadc 0x4d>): Android's VIRTUAL-SENSOR `wifi_therm`, weight 245. It was already polled
     * every round; the role only decides that its value is published as sensor.adc.wifi. */
    { DAGU_ADC5_PMIC_8150L, 0x4Du, DAGU_ADC5_KIND_NTC, DAGU_ADC5_ROLE_WIFI, "pm8150l_4d_therm" },
    { DAGU_ADC5_PMIC_8150L, 0x52u, DAGU_ADC5_KIND_NTC, DAGU_ADC5_ROLE_NONE, "pm8150l_52_therm" },
};

/* Copy one channel description out. FALSE for an index the table does not have, so a poll loop
 * cannot walk past the end of the table by miscounting. */
static inline BOOL dagu_adc5_channel_at(UINT32 index, DaguAdc5ChannelDesc *out)
{
    if ((out == nullptr) || (index >= DAGU_ADC5_CHANNEL_COUNT)) {
        return FALSE;
    }
    *out = gDaguAdc5Channels[index];
    return TRUE;
}

/* ---- code -> milli-degree Celsius --------------------------------------- */

/* The whole decode path for one completed conversion: error code first, then the kind's gain.
 * A NULL out is ignored; 0x8000, or a kind outside the enum, leaves *milliC untouched and
 * returns FALSE so a caller can never publish a fabricated temperature. */
static inline BOOL dagu_adc5_decode(DaguAdc5Kind kind, UINT16 code, INT32 *milliC)
{
    if (milliC == nullptr) {
        return FALSE;
    }
    if (dagu_adc5_code_is_error(code)) {
        return FALSE;
    }

    const INT64 microVolt = dagu_adc5_code_to_uv(code);
    switch (kind) {
        case DAGU_ADC5_KIND_DIE:
            *milliC = dagu_adc5_die_temp_mc(microVolt);
            return TRUE;
        case DAGU_ADC5_KIND_CHG:
            *milliC = dagu_adc5_chg_temp_mc(microVolt);
            return TRUE;
        case DAGU_ADC5_KIND_NTC:
            *milliC = dagu_adc5_ntc_milli_c(microVolt);
            return TRUE;
        default:
            return FALSE;
    }
}

/* ---- the plausibility window -------------------------------------------- */

/* The window a PMIC thermal reading must fall in before it is folded into the summary: the same
 * [-40 C, 125 C] DaguTsensCore.h uses for the hub, so a slot behind these channels never sees a
 * number from one collector that the other would have rejected. A die channel at 0x7FFF decodes
 * to ~789 C and an NTC below its first point clamps to -40 C; the clamp is a table artefact, the
 * 789 C is a bus fault, and neither belongs in a monitor. */
#define DAGU_ADC5_MILLI_C_MIN ((INT32)-40000)
#define DAGU_ADC5_MILLI_C_MAX ((INT32)125000)

static inline BOOL dagu_adc5_plausible(INT32 milliC)
{
    return ((milliC >= DAGU_ADC5_MILLI_C_MIN) && (milliC <= DAGU_ADC5_MILLI_C_MAX)) ? TRUE : FALSE;
}

/* ---- one round's summary ------------------------------------------------ */

typedef struct DaguAdc5Summary {
    BOOL valid;      /* at least one channel was plausible this round */
    UINT32 round;    /* monotonic: incremented by every dagu_adc5_summarize() call */
    UINT8 validCount;
    BOOL hasSkin;
    BOOL hasQuiet;
    BOOL hasDie;
    BOOL hasChgTemp;
    BOOL hasWifi;
    INT32 skinMilliC;
    INT32 quietMilliC;
    INT32 dieMilliC; /* maximum of the three die channels */
    INT32 chgTempMilliC;
    INT32 wifiMilliC; /* PM8150L 0x4D, the DT's `wifi_therm` */
    INT32 channelMilliC[DAGU_ADC5_CHANNEL_COUNT];
    BOOL channelValid[DAGU_ADC5_CHANNEL_COUNT];
} DaguAdc5Summary;

/* Zero everything, round included. A loop rather than `= {0}` so the same helper serves a zeroed
 * stack copy and the collector's file-scope instance. */
static inline VOID dagu_adc5_summary_reset(DaguAdc5Summary *out)
{
    if (out == nullptr) {
        return;
    }
    out->valid = FALSE;
    out->round = 0u;
    out->validCount = 0u;
    out->hasSkin = FALSE;
    out->hasQuiet = FALSE;
    out->hasDie = FALSE;
    out->hasChgTemp = FALSE;
    out->hasWifi = FALSE;
    out->skinMilliC = 0;
    out->quietMilliC = 0;
    out->dieMilliC = 0;
    out->chgTempMilliC = 0;
    out->wifiMilliC = 0;
    for (UINT32 index = 0u; index < DAGU_ADC5_CHANNEL_COUNT; ++index) {
        out->channelMilliC[index] = 0;
        out->channelValid[index] = FALSE;
    }
}

/* Fold one round's per-channel results into the summary and the five roles. Channels that are
 * invalid or outside the plausibility window are dropped here -- this is the last gate before a
 * monitor sees a number. A NULL `milliC`/`valid` zeroes the result (and still advances `round`);
 * a NULL `out` is ignored. */
static inline VOID dagu_adc5_summarize(const INT32 *milliC, const BOOL *valid, DaguAdc5Summary *out)
{
    if (out == nullptr) {
        return;
    }

    const UINT32 previousRound = out->round;
    dagu_adc5_summary_reset(out);
    out->round = previousRound + 1u;
    if ((milliC == nullptr) || (valid == nullptr)) {
        return;
    }

    for (UINT32 index = 0u; index < DAGU_ADC5_CHANNEL_COUNT; ++index) {
        if (valid[index] == FALSE) {
            continue;
        }
        const INT32 value = milliC[index];
        if (dagu_adc5_plausible(value) == FALSE) {
            continue;
        }

        out->channelMilliC[index] = value;
        out->channelValid[index] = TRUE;
        ++out->validCount;
        out->valid = TRUE;

        switch (gDaguAdc5Channels[index].role) {
            case DAGU_ADC5_ROLE_SKIN:
                out->skinMilliC = value;
                out->hasSkin = TRUE;
                break;
            case DAGU_ADC5_ROLE_QUIET:
                out->quietMilliC = value;
                out->hasQuiet = TRUE;
                break;
            case DAGU_ADC5_ROLE_CHG:
                out->chgTempMilliC = value;
                out->hasChgTemp = TRUE;
                break;
            case DAGU_ADC5_ROLE_WIFI:
                out->wifiMilliC = value;
                out->hasWifi = TRUE;
                break;
            case DAGU_ADC5_ROLE_DIE:
                /* A PMIC die zone is the hottest of its three dies: publishing the cold one
                 * would hide the hot one from every thermal policy. */
                if ((out->hasDie == FALSE) || (value > out->dieMilliC)) {
                    out->dieMilliC = value;
                    out->hasDie = TRUE;
                }
                break;
            default:
                break;
        }
    }
}

#endif /* DAGU_ADC5_CORE_H */

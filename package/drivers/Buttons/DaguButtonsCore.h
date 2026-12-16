/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The dagu's three physical keys and the pure logic around them (Xiaomi Pad 5 Pro 12.4, SM8250-AC "kona",
 * iPadOS 17.7.11-21H461). No IOKit, no registers touched here: DaguButtonsRuntime.cpp reads the PM8150
 * through package/_Qcom/spmi/DaguSpmiV5.h (the one shared arbiter bus, mapping and lock included), and a
 * host test can drive decode/debounce without a device.
 *
 * Where the keys are, and which register says so (all read-only, SPMI observer channels):
 *
 *   Power      PM8150 (SID 0) PON at peripheral 0x800 -> PPID 0x008. The DT names pon-type 0 "kpdpwr"
 *              (KEY_POWER) and pon-type 1 "resin" (KEY_VOLUMEDOWN) on the same block, and the kernel's
 *              qpnp-power-on.c reads both from one register: PON_RT_STS 0x810, bit 0 = kpdpwr, bit 1 = resin,
 *              each set while the key is held (QPNP_PON_KPDPWR_N_SET / QPNP_PON_RESIN_N_SET).
 *   Volume-    the same PON register, bit 1.
 *   Volume+    PM8150 GPIO6 at peripheral 0xC00 + 6 (pinctrl@c000 with qcom,gpios-disallowed 2 4 5 8), so
 *              PPID 0xC00 | 0x05 = 0xC05. The board's gpio_keys/node (xiaomi-sm8250-common.dtsi:77-88) wires
 *              it as <&pm8150_gpios 6 GPIO_ACTIVE_LOW> with a 15 ms debounce-interval, and the pinctrl driver's
 *              RT_STS for a PMIC GPIO is the pad level: bit 0 reads 1 while the line is high, so 0 = pressed.
 *
 * Both PON keys are debounced in hardware: the DT asks for qcom,pon-dbc-delay = <15625> (15.625 ms). Volume+
 * asks for 15 ms. The state machine below therefore samples every 10 ms and accepts a level only after three
 * equal samples in a row: 20 ms of agreement, past both numbers, with no PMIC configuration register written.
 *
 * The output mask is the set of Consumer bits of the owned IOHIDDevice's Report ID 2 (DaguHidInput.cpp):
 *   0x05 0x0C 0x09 0x40 0x09 0x30 0x09 0xE9 0x09 0xEA ... 0x95 0x04
 * declares four one-bit fields, in this order: Menu (0x40), Power (0x30), Volume Increment (0xE9), Volume
 * Decrement (0xEA). So bit 1 is Power, bit 2 Volume+, bit 3 Volume-. Bit 0 (Menu) is never produced: this
 * board has no Home key, and backboardd treats a synthetic Menu press as a Home gesture.
 *
 * Sources: refs/other/SM8250_UniXNU-tb371fc/package/Tb371fcButtons/Tb371fcButtonsCore.h (same SoC, same PMIC
 * layout) cross-checked against this board's own trees -- refs/dagu/kernel_devicetree/{qcom/kona.dtsi,
 * qcom/pm8150.dtsi, qcom/xiaomi-sm8250-common.dtsi} and refs/dagu/Xiaomi_Kernel_OpenSource/drivers/
 * {spmi/spmi-pmic-arb.c, pinctrl/qcom/pinctrl-spmi-gpio.c, input/misc/qpnp-power-on.c}. */
#ifndef DAGU_BUTTONS_CORE_H
#define DAGU_BUTTONS_CORE_H

#include <stdint.h>

/* ---- the arbiter itself is NOT described here any more -------------------------------
 * The window bases, sizes, channel geometry, command encoding and STATUS bits moved to
 * package/_Qcom/spmi/DaguSpmiV5.h, which is the one copy this tree shares -- and since the shared bus
 * (DaguSpmiV5.cpp) now owns the mapping and the transaction lock, this module no longer maps a window,
 * searches the PPID->APID table or arms a command itself. What is left here is the board's own facts:
 * which power-on block and which PMIC GPIO the three keys hang off, and how their bits decode.
 *
 * That is what removed the drift: this header used to say the "cnfg" window was 0x1000 bytes while the
 * device tree says 0x26000, and its private findApid raced the smb5 charger's over the same observer
 * channel (the board's `perr=4`). */


/* ---- the two peripherals, as PPIDs (sid << 8 | periph_id >> 8, v5 encoding; daguSpmiV5Ppid() in
 * package/_Qcom/spmi/DaguSpmiV5.h computes the same number from (sid, peripheral address)) ---- */
#define DAGU_PMIC_PON_PPID          0x008U   /* PM8150 PON at 0x800: power and volume- */
#define DAGU_PMIC_GPIO6_PPID        0x0C5U   /* PM8150 GPIO6 at 0xC00 + 6, 1-based pad: volume+ */

/* ---- register offsets inside a peripheral (RT_STS is 0x10 for both blocks) ---- */
#define DAGU_PON_RT_STS             0x10U
#define DAGU_GPIO_RT_STS            0x10U
#define DAGU_GPIO_TYPE              0x04U    /* expected 0x10 = PMIC_GPIO_TYPE */
#define DAGU_GPIO_SUBTYPE           0x05U    /* 0x10/0x11 = LV/MV pad: its dir field is only two bits */
#define DAGU_GPIO_MODE_CTL          0x40U    /* direction lives here; 0 = digital input */
#define DAGU_GPIO_DIG_PULL_CTL      0x42U    /* 0 = 30 uA pull-up, 4 = pull-down, 5 = no pull */
#define DAGU_GPIO_EN_CTL            0x46U    /* bit 7 = PMIC_GPIO_REG_MASTER_EN_SHIFT */

/* pinctrl-spmi-gpio.c: PMIC_GPIO_TYPE, PMIC_GPIO_SUBTYPE_GPIO_LV/MV, PMIC_GPIO_REG_MASTER_EN_SHIFT and the
 * two MODE_CTL direction encodings (LV/MV pads keep dir in bits 1:0, legacy pads in 6:4). */
#define DAGU_GPIO_TYPE_GPIO         0x10U
#define DAGU_GPIO_SUBTYPE_LV        0x10U
#define DAGU_GPIO_SUBTYPE_MV        0x11U
#define DAGU_GPIO_EN_ENABLED        (1U << 7)
#define DAGU_GPIO_LV_MODE_DIR_MASK  0x3U
#define DAGU_GPIO_MODE_DIR_SHIFT    4U
#define DAGU_GPIO_MODE_DIR_MASK     0x7U
#define DAGU_GPIO_MODE_DIGITAL_INPUT 0U
#define DAGU_GPIO_PULL_UP_30UA      0U
#define DAGU_GPIO_PULL_DOWN_10UA    4U
#define DAGU_GPIO_PULL_DISABLE      5U

/* ---- the three bits the register pair decodes into ---- */
#define DAGU_PON_KPDPWR             (1U << 0)   /* 1 = power held */
#define DAGU_PON_RESIN              (1U << 1)   /* 1 = volume- held */
#define DAGU_GPIO6_IN               (1U << 0)   /* 1 = volume+ line high; 0 = held (active low) */

/* ---- Consumer Report ID 2 bits, in the order the descriptor declares them ---- */
#define DAGU_BTN_MENU               (1U << 0)   /* never produced: no Home key on this board */
#define DAGU_BTN_POWER              (1U << 1)
#define DAGU_BTN_VOLUME_UP          (1U << 2)
#define DAGU_BTN_VOLUME_DOWN        (1U << 3)
#define DAGU_BTN_MASK               0x0FU       /* what DaguHidInput::buttonSendLocked forwards */

/* ---- sampling ---- */
#define DAGU_BUTTONS_POLL_MS        10U
/* Three equal samples 10 ms apart: 20 ms of agreement, past the PON's 15.625 ms hardware debounce and past
 * the 15 ms the DT asks for volume+. */
#define DAGU_BUTTONS_SAMPLES        3U
/* Consecutive failed reads that end the poll loop. Three is the whole window: a key must not stay pressed in
 * the HID device because the arbiter stopped answering. */
#define DAGU_BUTTONS_MAX_READ_ERRORS 3U

/* The pressed set, as Report ID 2 bits. PON bits are active high; GPIO6 is active low, so a clear input bit
 * means the key is down. Any combination may be held at once. */
static inline uint32_t dagu_buttons_decode(uint8_t pon_rt_sts, uint8_t gpio6_rt_sts)
{
    return ((pon_rt_sts & DAGU_PON_KPDPWR) ? DAGU_BTN_POWER : 0u) |
           ((pon_rt_sts & DAGU_PON_RESIN) ? DAGU_BTN_VOLUME_DOWN : 0u) |
           ((gpio6_rt_sts & DAGU_GPIO6_IN) ? 0u : DAGU_BTN_VOLUME_UP);
}

/* LEVEL -> edge converter. A new level counts only once it has been read the same way DAGU_BUTTONS_SAMPLES
 * times in a row; step() returns 1 when the stable set changes, so a bounce reports nothing and a held key
 * reports once.
 *
 * A failed read must not count toward a run: call dagu_buttons_debounce_restart() on it, which drops `seen`
 * to 0 and so restarts the countdown at the next good sample (candidate is kept, so an unchanged level then
 * still needs its full run -- that is what makes a bus glitch unable to fake a 20 ms agreement). */
struct DaguButtonsDebounce {
    uint32_t stable;
    uint32_t candidate;
    uint32_t seen;
};

static inline void dagu_buttons_debounce_init(struct DaguButtonsDebounce *debounce)
{
    debounce->stable = 0u;
    debounce->candidate = 0u;
    debounce->seen = 0u;
}

static inline void dagu_buttons_debounce_restart(struct DaguButtonsDebounce *debounce)
{
    debounce->seen = 0u;
}

static inline int dagu_buttons_step(struct DaguButtonsDebounce *debounce, uint32_t mask)
{
    if (mask != debounce->candidate) {
        debounce->candidate = mask;
        debounce->seen = 1u;
    } else if (debounce->seen < DAGU_BUTTONS_SAMPLES) {
        debounce->seen++;
    }
    if (debounce->seen < DAGU_BUTTONS_SAMPLES || debounce->stable == debounce->candidate) {
        return 0;
    }
    debounce->stable = debounce->candidate;
    return 1;
}

/* MODE_CTL's direction field, decoded the way pinctrl-spmi-gpio.c does it: the LV/MV pads (subtype 0x10,
 * 0x11) keep a two-bit direction in bits 1:0, every other pad a three-bit one in bits 6:4. */
static inline uint32_t dagu_buttons_gpio_direction(uint8_t subtype, uint8_t mode_ctl)
{
    if (subtype == DAGU_GPIO_SUBTYPE_LV || subtype == DAGU_GPIO_SUBTYPE_MV) {
        return (uint32_t)(mode_ctl & DAGU_GPIO_LV_MODE_DIR_MASK);
    }
    return (uint32_t)((mode_ctl >> DAGU_GPIO_MODE_DIR_SHIFT) & DAGU_GPIO_MODE_DIR_MASK);
}

/* The pull field, so the boot line can say whether the pad is left as the reference design wants it
 * (30 uA pull-up: the key shorts the pad to ground, springing back needs the pull). */
static inline uint32_t dagu_buttons_gpio_pull(uint8_t pull_ctl)
{
    return (uint32_t)(pull_ctl & 0x7u);
}

#endif /* DAGU_BUTTONS_CORE_H */

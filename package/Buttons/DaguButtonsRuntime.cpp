// SPDX-License-Identifier: BSD-2-Clause-Patent
// The dagu's three physical keys (Xiaomi Pad 5 Pro 12.4, SM8250-AC): one kernel thread reads the PM8150 through
// the SPMI PMIC arbiter's observer channels and hands each settled press set to the owned HID device
// (DaguHidInput.cpp) through dagu_hid_button_send().
//
// Read-only by construction. The observer window is a set of per-APID read-only channels: a command written to one
// starts a bus read and the answer lands in RDATA0. Nothing here writes a PMIC configuration register, so the PON's
// own key handling (reset, bark, the boot loader's pull configuration) is untouched, and the poll loop cannot
// disturb the power block that would otherwise reset the tablet mid-boot.
//
// Sequence, once, at the thread's start:
//   map      the arbiter's "core", "cnfg" and "obsrvr" windows (kona.dtsi:2901-2907), uncached;
//   check    arbiter version in [0x50000000, 0x70000000): v5 is the layout this file is written against;
//   resolve  PPID 0x008 (PON) and PPID 0x0C5 (GPIO6) to APIDs through the core's PPID->APID table, preferring the
//            APID this EE owns when a PPID maps more than one;
//   self-test GPIO6: TYPE == 0x10, EN_CTL bit 7 set, MODE_CTL a digital input, DIG_PULL_CTL logged;
//   poll     both RT_STS registers every 10 ms, debounce three samples, report on change.
//
// A read that fails three times in a row publishes an all-clear (mask 0) and ends the thread: a key must never stay
// pressed in the HID device because the bus stopped answering, and a dead arbiter is not worth a core for the
// whole boot.
//
// Register facts and the decode/debounce live in DaguButtonsCore.h (host-tested); the HID side is
// DaguHidInput::buttonSendLocked(), reached through the weak dagu_hid_button_send() so this archive links and runs
// even when the digitizer was not built in.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include "types.h"
#include "DebugUtil/DebugUtil.h"
#include "DaguButtonsCore.h"

/* Defined by DaguHidInput.cpp. Weak: with no digitizer linked in, the keys still poll and log, and the archive
 * still links (the same pattern A650Publish.cpp uses for the accelerator entry points). */
extern "C" INT32 dagu_hid_button_send(UINT32 mask) __attribute__((weak_import));

namespace {

/* One physical window, uncached: a register read must reach the arbiter, and the answer must not be a cache line
 * left over from a previous transaction. */
struct Window {
    IOMemoryMap *mapping = nullptr;
    volatile UINT8 *va = nullptr;

    BOOL map(UINT64 physical, UINT64 bytes)
    {
        IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
            (IOPhysicalAddress)physical, (IOByteCount)bytes, kIODirectionNone);
        if (memory == nullptr) {
            LOG_ERROR(TAG_CORE, CORE_BTN, "window phys=0x%llx bytes=0x%llx: descriptor failed\n", physical,
                      bytes);
            return false;
        }
        mapping = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        va = mapping != nullptr ? (volatile UINT8 *)mapping->getVirtualAddress() : nullptr;
        if (va == nullptr) {
            LOG_ERROR(TAG_CORE, CORE_BTN, "window phys=0x%llx bytes=0x%llx: map failed\n", physical, bytes);
            return false;
        }
        return true;
    }
};

/* Device registers: the compiler must not fold two polls of STATUS into one, and the read must not be served
 * from anything but the mapping. */
inline UINT32 rd(const volatile UINT8 *base, UINT32 offset)
{
    return *(const volatile UINT32 *)(base + offset);
}

inline void wr(volatile UINT8 *base, UINT32 offset, UINT32 value)
{
    *(volatile UINT32 *)(base + offset) = value;
}

/* One observer-channel byte read: PMIC_ARB_OP_EXT_READL with byte count 0, then poll STATUS until DONE. Returns 0
 * on success and a negative errno-like code otherwise (the reference board's read8 and Linux use the same shape:
 * -5 for a failed transaction, -110 for a timeout). */
INT32 read8(volatile UINT8 *channel, UINT8 address, UINT8 &value)
{
    wr(channel, DAGU_SPMI_CMD,
       DAGU_SPMI_CMD_EXT_READL | ((UINT32)address << DAGU_SPMI_CMD_ADDR_SHIFT));
    /* The arbiter must see the command before the first status poll. */
    OSSynchronizeIO();

    for (UINT32 poll = 0; poll < DAGU_SPMI_MAX_POLLS; poll++) {
        const UINT32 status = rd(channel, DAGU_SPMI_STATUS);
        if ((status & DAGU_SPMI_STS_DONE) != 0u) {
            if ((status & DAGU_SPMI_STS_ERR) != 0u) return -5;
            value = (UINT8)rd(channel, DAGU_SPMI_RDATA0);
            return 0;
        }
        IODelay(1);
    }
    return -110;
}

/* PPID -> APID over the core's PPID->APID table (pmic_arb_find_apid: entry = PPID << 8 for a valid channel).
 * Linux keeps the first entry and then prefers a later one owned by this EE; the ownership table lives in the
 * "cnfg" window at 0x700 + 4*apid. cnfg is optional: without it the first match is used, which is what the
 * reference board does. */
INT32 findApid(const Window &core, const Window *cnfg, UINT32 count, UINT32 ppid)
{
    INT32 found = -1;
    for (UINT32 apid = 0; apid < count; apid++) {
        const UINT32 entry = rd(core.va, DAGU_SPMI_APID_MAP + 4u * apid);
        if (entry == 0u) continue;   /* channel not mapped to any peripheral */
        if (((entry >> DAGU_SPMI_PPID_SHIFT) & DAGU_SPMI_PPID_MASK) != ppid) continue;
        if (found < 0) {
            found = (INT32)apid;
        }
        if (cnfg == nullptr) continue;
        if ((rd(cnfg->va, DAGU_SPMI_OWNERSHIP_MAP + 4u * apid) & DAGU_SPMI_OWNERSHIP_EE_MASK) == DAGU_SPMI_EE) {
            return (INT32)apid;      /* this EE owns it: the arbiter will serve reads for it */
        }
    }
    return found;
}

/* One observer channel: obsrvr + 0x10000 * ee + 0x80 * apid. */
volatile UINT8 *observerChannel(const Window &observers, UINT32 apid)
{
    return observers.va + DAGU_SPMI_OBS_EE_BASE * DAGU_SPMI_EE + DAGU_SPMI_OBS_STRIDE * apid;
}

/* [0] stage (1 mapped, 2 arbiter verified, 3 APIDs resolved, 4 GPIO6 verified, 5 polling; <0 failed),
 * [1] PON APID, [2] GPIO6 APID, [3] arbiter version, [4] APID count, [5] settled changes,
 * [6] failed reads, [7] last error. */
volatile INT32 gButtonStats[8] = {0};

VOID fail(UINT32 stage, INT32 error)
{
    gButtonStats[0] = -(INT32)stage;
    gButtonStats[7] = error;
    LOG_ERROR(TAG_CORE, CORE_BTN, "stopped at stage %u error=%d (version=0x%08x apids=%d pon=%d gpio6=%d)\n",
              stage, error, (UINT32)gButtonStats[3], gButtonStats[4], gButtonStats[1], gButtonStats[2]);
}

/* Tell the HID device what is held. Only the Consumer bits of Report ID 2 travel; a nullptr sink means the
 * digitizer was not linked in, which is not an error. Call with `mask` already debounced. */
VOID publish(UINT32 mask)
{
    /* With the digitizer absent there is nowhere to send the keys, but the decode still has to be visible: this
     * is the only evidence a board bring-up has that the register path works. -101 is kIOReturnNotAttached, in
     * the same shape the real call returns when its device is not up yet. */
    INT32 result = -101;
    if (&dagu_hid_button_send != nullptr) result = dagu_hid_button_send(mask);
    /* Press/release detail is DEBUG; a delivery failure is the only thing worth a WARN. */
    if (result != 0) {
        LOG_WARN(TAG_CORE, CORE_BTN, "mask=0x%x hid rc=%d\n", mask, result);
    } else {
        LOG_DEBUG(TAG_CORE, CORE_BTN, "mask=0x%x (%s%s%s) changed=%d hid rc=%d\n", mask,
                  (mask & DAGU_BTN_POWER) != 0u ? "power " : "",
                  (mask & DAGU_BTN_VOLUME_UP) != 0u ? "vol+ " : "",
                  (mask & DAGU_BTN_VOLUME_DOWN) != 0u ? "vol- " : "",
                  gButtonStats[5], result);
    }
}

VOID run(VOID *, wait_result_t)
{
    /* The mappings live for the boot: the thread never exits successfully, so there is nothing to unmap. */
    Window core, cnfg, observers;
    if (!core.map(DAGU_SPMI_CORE, DAGU_SPMI_CORE_BYTES) ||
        !observers.map(DAGU_SPMI_OBSRVR, DAGU_SPMI_OBSRVR_BYTES)) {
        fail(1, -12);
        return;
    }
    /* Optional: only sharpens the APID choice, and a board whose cnfg window is absent still gets its keys. */
    if (!cnfg.map(DAGU_SPMI_CNFG, DAGU_SPMI_CNFG_BYTES)) {
        LOG_WARN(TAG_CORE, CORE_BTN, "no ownership table; first APID match wins\n");
    }
    gButtonStats[0] = 1;

    const UINT32 version = rd(core.va, DAGU_SPMI_VERSION);
    const UINT32 count = rd(core.va, DAGU_SPMI_APID_COUNT) & DAGU_SPMI_APID_COUNT_MASK;
    gButtonStats[3] = (INT32)version;
    gButtonStats[4] = (INT32)count;
    if (version < DAGU_SPMI_VERSION_V5_MIN || version >= DAGU_SPMI_VERSION_V6_MIN) {
        LOG_ERROR(TAG_CORE, CORE_BTN, "arbiter version 0x%08x is not v5; observer layout unknown\n",
                  version);
        fail(2, -19);
        return;
    }
    if (count == 0u || count > DAGU_SPMI_MAX_APIDS) {
        LOG_ERROR(TAG_CORE, CORE_BTN, "arbiter reports %u APIDs (limit %u)\n", count,
                  DAGU_SPMI_MAX_APIDS);
        fail(2, -19);
        return;
    }
    gButtonStats[0] = 2;

    const INT32 ponApid = findApid(core, cnfg.va != nullptr ? &cnfg : nullptr, count, DAGU_PMIC_PON_PPID);
    const INT32 gpioApid = findApid(core, cnfg.va != nullptr ? &cnfg : nullptr, count, DAGU_PMIC_GPIO6_PPID);
    gButtonStats[1] = ponApid;
    gButtonStats[2] = gpioApid;
    LOG_DEBUG(TAG_CORE, CORE_BTN, "arbiter=0x%08x ee=%u apids=%u pon_apid=%d gpio6_apid=%d\n", version,
              DAGU_SPMI_EE, count, ponApid, gpioApid);
    if (ponApid < 0 || gpioApid < 0) {
        LOG_ERROR(TAG_CORE, CORE_BTN, "missing observer channel (pon=%d gpio6=%d)\n", ponApid,
                  gpioApid);
        fail(3, -19);
        return;
    }
    gButtonStats[0] = 3;

    volatile UINT8 *pon = observerChannel(observers, (UINT32)ponApid);
    volatile UINT8 *gpio = observerChannel(observers, (UINT32)gpioApid);

    /* Boot self-test of the volume+ pad. The firmware configures PM8150 GPIO6; this only reads it back, so a pad
     * that some earlier stage left as an output shows up here instead of as a key that never fires. */
    UINT8 type = 0, subtype = 0, mode = 0, pull = 0, enable = 0;
    INT32 result = read8(gpio, DAGU_GPIO_TYPE, type);
    if (result == 0) result = read8(gpio, DAGU_GPIO_SUBTYPE, subtype);
    if (result == 0) result = read8(gpio, DAGU_GPIO_MODE_CTL, mode);
    if (result == 0) result = read8(gpio, DAGU_GPIO_DIG_PULL_CTL, pull);
    if (result == 0) result = read8(gpio, DAGU_GPIO_EN_CTL, enable);
    const UINT32 direction = dagu_buttons_gpio_direction(subtype, mode);
    const UINT32 pull_field = dagu_buttons_gpio_pull(pull);
    LOG_DEBUG(TAG_CORE, CORE_BTN,
              "gpio6 type=0x%02x subtype=0x%02x mode=0x%02x dir=%u pull=0x%02x en=0x%02x rc=%d\n", type,
              subtype, mode, direction, pull, enable, result);
    if (result != 0) {
        fail(4, result);
        return;
    }
    if (type != DAGU_GPIO_TYPE_GPIO) {
        LOG_ERROR(TAG_CORE, CORE_BTN, "gpio6 is not a GPIO (type=0x%02x)\n", type);
        fail(4, -22);
        return;
    }
    if ((enable & DAGU_GPIO_EN_ENABLED) == 0u) {
        LOG_ERROR(TAG_CORE, CORE_BTN, "gpio6 pad disabled (en=0x%02x)\n", enable);
        fail(4, -22);
        return;
    }
    if (direction != DAGU_GPIO_MODE_DIGITAL_INPUT) {
        LOG_ERROR(TAG_CORE, CORE_BTN, "gpio6 is not an input (dir=%u mode=0x%02x)\n", direction, mode);
        fail(4, -22);
        return;
    }
    /* The pull is the reference design's business, not a precondition: report it and go on. A pad with no pull-up
     * still reads as a key, it just floats when the key is open. */
    if (pull_field != DAGU_GPIO_PULL_UP_30UA) {
        LOG_WARN(TAG_CORE, CORE_BTN, "gpio6 pull=0x%x (expected 0x%x = 30 uA pull-up); volume+ may float\n",
                 pull_field, (UINT32)DAGU_GPIO_PULL_UP_30UA);
    }
    gButtonStats[0] = 4;

    struct DaguButtonsDebounce debounce;
    dagu_buttons_debounce_init(&debounce);
    UINT32 errors = 0;

    LOG_INFO(TAG_CORE, CORE_BTN, "SPMI buttons ready: arbiter=0x%08x pon_apid=%d gpio6_apid=%d poll=%u ms\n",
             version, ponApid, gpioApid, DAGU_BUTTONS_POLL_MS);
    gButtonStats[0] = 5;
    for (;;) {
        IOSleep(DAGU_BUTTONS_POLL_MS);
        UINT8 ponStatus = 0, gpioStatus = 0;
        result = read8(pon, DAGU_PON_RT_STS, ponStatus);
        if (result == 0) result = read8(gpio, DAGU_GPIO_RT_STS, gpioStatus);
        if (result != 0) {
            /* A failed read must not count toward a run of equal samples. */
            dagu_buttons_debounce_restart(&debounce);
            gButtonStats[6] = gButtonStats[6] + 1;
            if (++errors < DAGU_BUTTONS_MAX_READ_ERRORS) {
                LOG_DEBUG(TAG_CORE, CORE_BTN, "read failed rc=%d errors=%u\n", result, errors);
                continue;
            }
            /* Never leave a held key on a dead bus. publish() is reached even when no key is held, so the HID
            * side sees an explicit all-clear once instead of keeping the last report it was given. */
            debounce.stable = 0u;
            debounce.candidate = 0u;
            publish(0u);
            LOG_ERROR(TAG_CORE, CORE_BTN, "bus dead after %u read errors (rc=%d); producer stopped\n",
                      errors, result);
            fail(5, result);
            return;
        }
        errors = 0;

        const UINT32 mask = dagu_buttons_decode(ponStatus, gpioStatus);
        if (!dagu_buttons_step(&debounce, mask)) continue;
        if (gButtonStats[5] < 2) {
            LOG_VERBOSE(TAG_CORE, CORE_BTN, "raw pon=0x%02x gpio6=0x%02x -> mask=0x%x\n", ponStatus,
                        gpioStatus, debounce.stable);
        }
        publish(debounce.stable);
        gButtonStats[5] = gButtonStats[5] + 1;
    }
}

volatile BOOL gStarted = false;

}  // namespace

extern "C" void dagu_buttons_runtime_start(void)
{
    if (__atomic_load_n(&gStarted, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&gStarted, true, __ATOMIC_RELEASE);
    thread_t worker = THREAD_NULL;
    const kern_return_t created = kernel_thread_start(run, nullptr, &worker);
    if (created != KERN_SUCCESS) {
        __atomic_store_n(&gStarted, false, __ATOMIC_RELEASE);
        fail(0, (INT32)created);
        return;
    }
    thread_deallocate(worker);
    LOG_DEBUG(TAG_CORE, CORE_BTN, "runtime thread started\n");
}

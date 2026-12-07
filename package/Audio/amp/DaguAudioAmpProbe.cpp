/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu 4x CS35L41 speaker survey: the hardware half of package/Audio/amp.
 *
 *   bus 0  qupv3_se1_i2c @ 0x00984000  SDA/SCL TLMM 4/5   (NORTH, func 1)  BR @ 0x40, BL @ 0x41
 *   bus 1  qupv3_se3_i2c @ 0x0098C000  SDA/SCL TLMM 119/120 (NORTH, func 1) TL @ 0x41, TR @ 0x43
 *
 * Both engines live in QUPv3 wrap0 and are clocked through GCC 0x52008 (DAGU_VOTE_WRAP0_AUDIO
 * in package/common/qcom/Sm8250Qcom.h). The Android kernel owns these two busses, so the boot
 * loader already loaded the GENI I2C firmware; this file only re-votes the branches, muxes the
 * pins where they still read as GPIO, and prepares FIFO mode. The same 400 kHz fallback as
 * package/Sensors/dagu/DaguFuelGauge.cpp is kept for the case the engine came up unclocked.
 *
 * Every transfer is a 4-byte big-endian register address write with the stop condition held
 * (GENI's write phase) followed by a 4-byte read -- geni_i2c_start_read_buffer accepts a
 * command length of 1..8 bytes and an arbitrary read length, so 4+4 is directly supported and
 * no byte-splitting is needed. Polling is bounded (kWordTimeoutUs) and a transfer that stops
 * answering is cancelled, then aborted, before the probe gives up on that amplifier. A bus
 * whose FW revision does not report the I2C protocol (ABL did not preload it) or whose
 * GENI_IF_DISABLE is set is recorded and skipped: this file never waits for hardware that is
 * not there. Register writes are deliberately not issued here; Phase A only identifies.
 *
 * No OSMetaClass, no workloop, no interrupt: the driver that calls this decides when. All
 * globals are constant-initialized PODs, so the object has no __GLOBAL__sub_I_* constructor. */
#include "types.h"
#include "DaguAudioAmpProbe.h"
#include "DaguCs35l41Core.h"

/* Compiled in place under package/Audio/amp: the relative paths reach the shared units. A
 * build that stages sources elsewhere supplies -I package/common -I package/Backlight
 * -I package/common/qcom instead. */
#if __has_include("../../common/DebugUtil/DebugUtil.h")
#include "../../common/DebugUtil/DebugUtil.h"
#include "../../Backlight/GeniI2c.h"
#include "../../common/qcom/Sm8250Qcom.h"
#else
#include "DebugUtil/DebugUtil.h"
#include "GeniI2c.h"
#include "Sm8250Qcom.h"
#endif

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>

namespace {

constexpr UINT64 kGccBase = DAGU_GCC_BASE;
constexpr UINT32 kGccSize = DAGU_GCC_SIZE;
constexpr UINT32 kGccVote = DAGU_GCC_QUP_VOTE;
constexpr UINT32 kGccAudioBits = DAGU_VOTE_WRAP0_AUDIO;

/* QUPv3 wrap0 SE1 and SE3 (qupv3_se1_i2c / qupv3_se3_i2c), 16 KiB windows. */
constexpr UINT64 kEngineBase[DAGU_AUDIO_AMP_BUS_COUNT] = {0x00984000ull, 0x0098C000ull};
constexpr UINT64 kEngineSize = 0x4000;

/* SDA/SCL per bus, all NORTH and all function 1 (qup1 / qup3). Never GPIO 110/121: those
 * are the hall sensor's. */
struct Pin {
    UINT32 tile;
    UINT32 gpio;
};
constexpr Pin kBusPins[DAGU_AUDIO_AMP_BUS_COUNT][2] = {
    {{DAGU_TLMM_NORTH, 4u}, {DAGU_TLMM_NORTH, 5u}},
    {{DAGU_TLMM_NORTH, 119u}, {DAGU_TLMM_NORTH, 120u}},
};
constexpr UINT32 kQupFunc = 1u;

/* Reset lines live on three different tiles (see the board table in s0-facts.md 2.2). */
struct AmpReset {
    UINT32 tile;
    UINT32 gpio;
};
constexpr AmpReset kReset[DAGU_AUDIO_AMP_COUNT] = {
    {DAGU_TLMM_NORTH, 6u},
    {DAGU_TLMM_SOUTH, 62u},
    {DAGU_TLMM_NORTH, 78u},
    {DAGU_TLMM_WEST, 144u},
};

/* SM8250 i2c-qcom-geni.c 400 kHz: {div = 2, high = 7, low = 10, cycle = 24}. */
constexpr UINT32 kSclCounters400k = (7u << 20) | (10u << 10) | 24u;
constexpr UINT32 kClkCfg400k = (2u << 4) | 1u;

constexpr UINT32 kResetLowUs = 5000;   /* reset held low */
constexpr UINT32 kResetHighUs = 15000; /* release settling time */
constexpr UINT32 kWordTimeoutUs = 10000;
constexpr UINT32 kPollUs = 50;
constexpr UINT32 kQuiescePollUs = 1;

struct Window {
    IOMemoryMap *map;
    volatile UINT32 *va;
};

struct BusRuntime {
    GeniI2c geni;
    Window se;
};

/* Board identities are constant, and so is the object: no dynamic initializer. */
DaguAudioAmpSurvey gSurvey = {
    false,
    {{0x00984000ull, false, 0u, 0u, 0u, 0u}, {0x0098C000ull, false, 0u, 0u, 0u, 0u}},
    {
        {"BR", 0u, 0x40u, 6u, false, 0, 0u, 0u},
        {"BL", 0u, 0x41u, 62u, false, 0, 0u, 0u},
        {"TL", 1u, 0x41u, 78u, false, 0, 0u, 0u},
        {"TR", 1u, 0x43u, 144u, false, 0, 0u, 0u},
    },
    0u,
};

UINT32 rd(volatile UINT32 *base, UINT32 reg) { return base[reg / 4]; }

void wr(volatile UINT32 *base, UINT32 reg, UINT32 value)
{
    base[reg / 4] = value;
    /* Device registers: the engine must not see the next access before this one landed. */
    __asm__ volatile("dsb sy" ::: "memory");
}

UINT32 ioRead(void *ctx, UINT32 reg) { return rd(static_cast<volatile UINT32 *>(ctx), reg); }

void ioWrite(void *ctx, UINT32 reg, UINT32 value)
{
    wr(static_cast<volatile UINT32 *>(ctx), reg, value);
}

/* One physical window, uncached: reads and writes go straight to the device. */
BOOL mapWindow(Window &window, UINT64 base, UINT64 size)
{
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)base, (IOByteCount)size, kIODirectionNone);
    if (!memory) return false;
    window.map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    window.va = window.map ? reinterpret_cast<volatile UINT32 *>(window.map->getVirtualAddress())
                           : nullptr;
    return window.va != nullptr;
}

void unmapWindow(Window &window)
{
    if (window.map) window.map->release();
    window.map = nullptr;
    window.va = nullptr;
}

/* Brings a wedged engine back to idle: cancel, then abort, then give up (GeniI2c.c). */
BOOL quiesce(GeniI2c *geni)
{
    for (UINTN stage = 0; stage < 3 && geni_i2c_busy(geni); ++stage) {
        (void)geni_i2c_timeout(geni);
        for (UINT32 us = 0; us < 2000 && geni_i2c_busy(geni); ++us) {
            (void)geni_i2c_poll(geni);
            IODelay(kQuiescePollUs);
        }
    }
    return !geni_i2c_busy(geni);
}

/* One I2C line: function 1 (qup), no pull, 2 mA, input (the engine drives the pad). A pin
 * the boot loader already muxed off GPIO is left as found; a pin on a third function is
 * reported and left alone, since the bus will then stay silent and the survey records it. */
BOOL muxPin(const Pin &pin)
{
    Window window = {nullptr, nullptr};
    if (!mapWindow(window, dagu_tlmm_pin_base(pin.tile, pin.gpio), DAGU_TLMM_GPIO_STRIDE)) {
        return false;
    }
    const UINT32 ctl = rd(window.va, DAGU_TLMM_CTL);
    const UINT32 func = (ctl & DAGU_TLMM_CFG_FUNC_MASK) >> 2;
    BOOL usable = true;
    if (func == 0u) {
        wr(window.va, DAGU_TLMM_CTL, dagu_tlmm_pin_cfg(kQupFunc, DAGU_TLMM_PULL_NONE, 0u, 0));
        LOG_DEBUG(TAG_AUDIO, AUDIO_AMP, "gpio %u muxed to func %u (ctl 0x%x)\n",
                  (unsigned)pin.gpio, (unsigned)kQupFunc, (unsigned)ctl);
    } else if (func == kQupFunc) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_AMP, "gpio %u already func %u, ctl left 0x%x\n",
                  (unsigned)pin.gpio, (unsigned)func, (unsigned)ctl);
    } else {
        usable = false;
        LOG_WARN(TAG_AUDIO, AUDIO_AMP, "gpio %u is func %u, not %u; bus may stay silent\n",
                 (unsigned)pin.gpio, (unsigned)func, (unsigned)kQupFunc);
    }
    unmapWindow(window);
    return usable;
}

/* Reset is active-high on this board: drive the pad low for 5 ms, then high and let the
 * amplifier settle for 15 ms before the first transfer. The line is left high (released). */
BOOL pulseReset(UINT32 index)
{
    Window window = {nullptr, nullptr};
    const AmpReset &reset = kReset[index];
    if (!mapWindow(window, dagu_tlmm_pin_base(reset.tile, reset.gpio), DAGU_TLMM_GPIO_STRIDE)) {
        return false;
    }
    /* Function 0 (plain GPIO), no pull, 2 mA, output enable. */
    wr(window.va, DAGU_TLMM_CTL, dagu_tlmm_pin_cfg(0u, DAGU_TLMM_PULL_NONE, 0u, 1));
    wr(window.va, DAGU_TLMM_IO, 0u);
    IODelay(kResetLowUs);
    wr(window.va, DAGU_TLMM_IO, DAGU_TLMM_IO_OUT);
    IODelay(kResetHighUs);
    unmapWindow(window);
    LOG_DEBUG(TAG_AUDIO, AUDIO_AMP, "reset gpio %u pulsed low %u us, high %u us\n",
              (unsigned)reset.gpio, (unsigned)kResetLowUs, (unsigned)kResetHighUs);
    return true;
}

/* Votes the QUPv3 wrap0 branches in (they may have been gated off by whatever ran before),
 * leaving every other bit in the register alone. */
BOOL voteClocks()
{
    Window gcc = {nullptr, nullptr};
    if (!mapWindow(gcc, kGccBase, kGccSize)) return false;
    wr(gcc.va, kGccVote, rd(gcc.va, kGccVote) | kGccAudioBits);
    unmapWindow(gcc);
    return true;
}

/* Maps one engine, records what the boot loader left behind, applies the SM8250 400 kHz
 * fallback only when the timing reads back as unset, then prepares FIFO mode. When the
 * engine does not report the I2C protocol (or GENI_IF_DISABLE is set) nothing is written:
 * the bus is recorded and skipped, which is the whole safety contract of this file. */
BOOL prepareEngine(BusRuntime &runtime, UINT32 index, DaguAudioAmpBusInfo *info)
{
    if (!mapWindow(runtime.se, kEngineBase[index], kEngineSize)) return false;
    volatile UINT32 *va = runtime.se.va;
    info->base = kEngineBase[index];
    info->fw_rev = rd(va, GENI_FW_REVISION);
    info->if_dis = rd(va, GENI_IF_DISABLE);
    info->scl_raw = rd(va, GENI_SCL_COUNTERS);

    const UINT32 proto = (info->fw_rev >> 8) & 0xffu;
    const UINT32 clock = rd(va, GENI_CLK_CFG);
    /* geni_i2c_prepare() would report the same word; fill it even when the bus is skipped. */
    info->proto_clk = (proto << 24) | (clock & 0xFFFFFFu);
    if (proto != GENI_PROTO_I2C || (info->if_dis & 1u) != 0u) {
        info->prepared = false;
        LOG_WARN(TAG_AUDIO, AUDIO_AMP,
                 "bus %u engine not I2C (fw=0x%x proto=%u if_dis=0x%x scl=0x%x); skipped\n",
                 (unsigned)index, (unsigned)info->fw_rev, (unsigned)proto,
                 (unsigned)info->if_dis, (unsigned)info->scl_raw);
        return false;
    }

    if ((clock & 1u) == 0u || info->scl_raw == 0u) {
        wr(va, 0x28u, rd(va, 0x28u) | 0x7fu);  /* GENI_CGC_CTRL */
        wr(va, 0xe30u, rd(va, 0xe30u) | 0xfu); /* SE_DMA_GENERAL_CFG */
        wr(va, 0x24u, 0x7fu);                  /* GENI_OUTPUT_CTRL */
        wr(va, 0x20u, 1u);                     /* GENI_FORCE_DEFAULT_REG */
        wr(va, 0xe18u, 0u);                    /* SE_GSI_EVENT_EN */
        if ((clock & 1u) == 0u) wr(va, GENI_CLK_CFG, kClkCfg400k);
        if (info->scl_raw == 0u) wr(va, GENI_SCL_COUNTERS, kSclCounters400k);
        LOG_DEBUG(TAG_AUDIO, AUDIO_AMP, "bus %u applied 400 kHz fallback (clk=0x%x scl=0x%x)\n",
                  (unsigned)index, (unsigned)clock, (unsigned)info->scl_raw);
    }

    const GeniIo io = {ioRead, ioWrite, (void *)va};
    /* The address is set per amplifier before each transfer; any legal value prepares. */
    info->prepared = geni_i2c_prepare(&runtime.geni, &io, 0u, &info->proto_clk) == 0;
    if (!info->prepared) {
        LOG_WARN(TAG_AUDIO, AUDIO_AMP, "bus %u GENI prepare failed (cfg=0x%x if_dis=0x%x)\n",
                 (unsigned)index, (unsigned)info->proto_clk, (unsigned)info->if_dis);
    }
    return info->prepared;
}

/* One 4-byte big-endian register read: the command phase writes {reg[31:24]..reg[7:0]}
 * holding the stop condition, the read phase clocks 4 value bytes back. The whole step is
 * bounded by kWordTimeoutUs; anything that stops answering is cancelled then aborted. */
BOOL readRegister(BusRuntime &runtime, UINT8 address, UINT32 reg, UINT32 *value)
{
    GeniI2c *geni = &runtime.geni;
    UINT8 command[4];
    UINT8 data[4] = {0u, 0u, 0u, 0u};
    dagu_cs35l41_be32_encode(command, reg);
    geni->address = address;
    if (geni_i2c_start_read_buffer(geni, command, 4u, data, 4u) != 0) {
        (void)quiesce(geni);
        return false;
    }
    for (UINT32 us = 0;; us += kPollUs) {
        const INT32 result = geni_i2c_busy(geni) ? geni_i2c_poll(geni) : GeniDone;
        if (result == GeniDone) break;
        if (result == GeniFailed) return false;
        if (us >= kWordTimeoutUs) {
            (void)geni_i2c_timeout(geni);
            (void)quiesce(geni);
            return false;
        }
        IODelay(kPollUs);
    }
    *value = dagu_cs35l41_be32_decode(data);
    return true;
}

/* Reads DEVID and REVID for every amplifier on one prepared bus. The first transfer of a
 * dead bus fails within the bounded timeout, so the second one is still attempted (it may
 * be the only chip that is actually soldered) and the survey then moves on. */
void surveyBus(UINT32 bus, BOOL pulse_reset, DaguAudioAmpSurvey *survey)
{
    BusRuntime runtime = {};
    if (!prepareEngine(runtime, bus, &survey->bus[bus])) {
        unmapWindow(runtime.se);
        return;
    }

    for (UINT32 index = 0; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        DaguCs35l41Info *amp = &survey->amp[index];
        if ((UINT32)amp->bus != bus) continue;
        if (pulse_reset && !pulseReset(index)) {
            LOG_WARN(TAG_AUDIO, AUDIO_AMP, "%s reset gpio %u map failed\n", amp->name,
                     (unsigned)kReset[index].gpio);
        }
        UINT32 devid = 0u;
        UINT32 revid = 0u;
        if (!readRegister(runtime, amp->addr, DAGU_CS35L41_REG_DEVID, &devid)) {
            amp->rc = -1;
            LOG_WARN(TAG_AUDIO, AUDIO_AMP,
                     "%s (bus %u addr 0x%02x) DEVID read failed err=%u/0x%x\n",
                     amp->name, (unsigned)bus, (unsigned)amp->addr,
                     (unsigned)runtime.geni.error, (unsigned)runtime.geni.error_status);
            continue;
        }
        amp->rc = 0;
        amp->devid = devid;
        amp->present = dagu_cs35l41_devid_valid(devid);
        if (!readRegister(runtime, amp->addr, DAGU_CS35L41_REG_REVID, &revid)) {
            amp->rc = -1;
            LOG_WARN(TAG_AUDIO, AUDIO_AMP, "%s REVID read failed err=%u/0x%x\n", amp->name,
                     (unsigned)runtime.geni.error, (unsigned)runtime.geni.error_status);
        } else {
            amp->revid = revid;
        }
        LOG_DEBUG(TAG_AUDIO, AUDIO_AMP, "%s bus=%u addr=0x%02x devid=0x%08x revid=0x%08x rc=%d\n",
                  amp->name, (unsigned)bus, (unsigned)amp->addr, (unsigned)devid,
                  (unsigned)revid, (int)amp->rc);
        if (amp->present) survey->present_mask |= BIT(index);
    }
    LOG_DEBUG(TAG_AUDIO, AUDIO_AMP, "bus %u base=0x%llx cfg=0x%x if_dis=0x%x scl=0x%x "
                                    "err=%u/0x%x to=%u\n",
              (unsigned)bus, (unsigned long long)survey->bus[bus].base,
              (unsigned)survey->bus[bus].proto_clk, (unsigned)survey->bus[bus].if_dis,
              (unsigned)survey->bus[bus].scl_raw, (unsigned)runtime.geni.error,
              (unsigned)runtime.geni.error_status, (unsigned)runtime.geni.timeouts);
    unmapWindow(runtime.se);
}

/* Resets the volatile half of the survey, keeping the constant board identities. */
void resetSurvey(DaguAudioAmpSurvey *survey)
{
    survey->probed = false;
    survey->present_mask = 0u;
    for (UINT32 index = 0; index < DAGU_AUDIO_AMP_BUS_COUNT; ++index) {
        survey->bus[index].base = kEngineBase[index];
        survey->bus[index].prepared = false;
        survey->bus[index].proto_clk = 0u;
        survey->bus[index].fw_rev = 0u;
        survey->bus[index].if_dis = 0u;
        survey->bus[index].scl_raw = 0u;
    }
    for (UINT32 index = 0; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        survey->amp[index].present = false;
        survey->amp[index].rc = -1;
        survey->amp[index].devid = 0u;
        survey->amp[index].revid = 0u;
    }
}

}  // namespace

extern "C" VOID dagu_audio_amp_probe_run(BOOL pulse_reset, DaguAudioAmpSurvey *out)
{
    /* TAG_AUDIO may already carry the ADSP/HAL/DMIC bits: add this collector's bit at
     * INFO/WARN/ERROR instead of replacing the module mask, then let dagu-log-audio-* win. */
    const UINT64 ampBit = DEBUGUTIL_SUB_BIT(AUDIO_AMP);
    DebugUtil::SetMask(TAG_AUDIO, LVL_I, DebugUtil::GetMask(TAG_AUDIO, LVL_I) | ampBit);
    DebugUtil::SetMask(TAG_AUDIO, LVL_W, DebugUtil::GetMask(TAG_AUDIO, LVL_W) | ampBit);
    DebugUtil::SetMask(TAG_AUDIO, LVL_E, DebugUtil::GetMask(TAG_AUDIO, LVL_E) | ampBit);
    DebugUtil::ApplyBootArgs(TAG_AUDIO, MASK_ALL);

    resetSurvey(&gSurvey);
    if (!voteClocks()) {
        LOG_ERROR(TAG_AUDIO, AUDIO_AMP, "gcc window map failed; I2C engines may stay gated\n");
    }

    for (UINT32 bus = 0; bus < DAGU_AUDIO_AMP_BUS_COUNT; ++bus) {
        /* Both lines of the pair are muxed even when the first fails: a half-muxed bus is
         * worse than a recorded one. A pin that cannot be muxed does not stop the survey --
         * the engine prepare and the bounded reads decide whether anything answers. */
        if (!muxPin(kBusPins[bus][0])) {
            LOG_WARN(TAG_AUDIO, AUDIO_AMP, "bus %u SDA not on qup; may stay silent\n",
                     (unsigned)bus);
        }
        if (!muxPin(kBusPins[bus][1])) {
            LOG_WARN(TAG_AUDIO, AUDIO_AMP, "bus %u SCL not on qup; may stay silent\n",
                     (unsigned)bus);
        }
        surveyBus(bus, pulse_reset, &gSurvey);
    }

    gSurvey.probed = true;
    LOG_INFO(TAG_AUDIO, AUDIO_AMP, "CS35L41 mask=0x%x BR=%d BL=%d TL=%d TR=%d\n",
             (unsigned)gSurvey.present_mask, gSurvey.amp[0].present ? 1 : 0,
             gSurvey.amp[1].present ? 1 : 0, gSurvey.amp[2].present ? 1 : 0,
             gSurvey.amp[3].present ? 1 : 0);
    for (UINT32 bus = 0; bus < DAGU_AUDIO_AMP_BUS_COUNT; ++bus) {
        if (!gSurvey.bus[bus].prepared) {
            LOG_WARN(TAG_AUDIO, AUDIO_AMP, "bus %u not usable (proto_clk=0x%x if_dis=0x%x)\n",
                     (unsigned)bus, (unsigned)gSurvey.bus[bus].proto_clk,
                     (unsigned)gSurvey.bus[bus].if_dis);
        }
    }

    if (out && out != &gSurvey) {
        for (UINT32 index = 0; index < DAGU_AUDIO_AMP_BUS_COUNT; ++index) {
            out->bus[index] = gSurvey.bus[index];
        }
        for (UINT32 index = 0; index < DAGU_AUDIO_AMP_COUNT; ++index) {
            out->amp[index] = gSurvey.amp[index];
        }
        out->present_mask = gSurvey.present_mask;
        out->probed = gSurvey.probed;
    }
}

extern "C" const DaguAudioAmpSurvey *dagu_audio_amp_last_survey(VOID) { return &gSurvey; }

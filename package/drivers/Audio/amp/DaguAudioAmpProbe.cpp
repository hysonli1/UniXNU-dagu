/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu 4x CS35L41 speaker survey: the hardware half of package/Audio/amp.
 *
 *   bus 0  qupv3_se1_i2c @ 0x00984000  SDA/SCL TLMM 4/5   (NORTH, func 1)  BR @ 0x40, BL @ 0x41
 *   bus 1  qupv3_se3_i2c @ 0x0098C000  SDA/SCL TLMM 119/120 (NORTH, func 1) TL @ 0x41, TR @ 0x43
 *
 * Both engines live in QUPv3 wrap0 and are clocked through GCC 0x52008 (wrap0 fabric + SE1/SE3
 * in package/_Qcom/clk/KonaClkTable.h). The Android kernel owns these two busses, so the boot
 * loader already loaded the GENI I2C firmware; this file only re-votes the branches, muxes the
 * pins where they still read as GPIO, and prepares FIFO mode. The same 400 kHz fallback as
 * package/Sensors/dagu/DaguFuelGauge.cpp is kept for the case the engine came up unclocked.
 *
 * Every transfer is a 4-byte big-endian register address write with the stop condition held
 * (GENI's write phase) followed by a 4-byte read. Who issues it, after Wave 1: package/_Qcom/geni.
 * QcomGeniI2cBus accepts any command length and any read length the firmware can pack, so 4+4 is
 * one call, and the slave address is part of the transaction -- this file used to write
 * geni->address from the outside, which is precisely the race two amplifiers on one engine would
 * lose. The bus also owns the bounded poll, the cancel->abort recovery and the 400 kHz fallback;
 * the hand-written pumpTransfer/quiesce copies are gone.
 *
 * package/_Qcom/clk owns GCC 0x52008 (qcomGccVoteSet is set-only, so a neighbour's engine cannot be
 * gated off from here) and package/_Qcom/pinctrl owns every pad (qcomTlmmConfig writes ctl[9:0] only,
 * so the egpio/reserved state above bit 9 survives both the I2C mux and a reset pulse).
 *
 * A bus whose FW revision does not report the I2C protocol (ABL did not preload it) or whose
 * GENI_IF_DISABLE is set is recorded and skipped: this file never waits for hardware that is not
 * there. Register writes are deliberately not issued by the survey; only Phase C's power-up/down
 * programs write.
 *
 * No OSMetaClass, no workloop, no interrupt: the driver that calls this decides when. All
 * globals are constant-initialized PODs, so the object has no __GLOBAL__sub_I_* constructor. */
#include "types.h"
#include "DaguAudioAmpProbe.h"
#include "DaguCs35l41Core.h"
#include "DaguCs35l41Dsp.h"
#include "debug/DebugUtil.h"

/* package/_Qcom on the include path (the build that stages these sources passes
 * -I <device>/package/_Qcom -I <device>/package/Common/mmio). */
#include "soc/Qcom/clk/QcomClk.h"
#include "soc/Qcom/geni/QcomGeniI2cBus.h"
#include "soc/Qcom/pinctrl/QcomTlmm.h"

#include <IOKit/IOLib.h>

namespace {

constexpr UINT32 kGccVote = QCOM_GCC_APCS_CLOCK_BRANCH_ENA_VOTE;
/* wrap0's four fabric branches plus the two serial engines the four speakers hang off: SE1
 * (i2c@984000, BIT(11)) and SE3 (i2c@98c000, BIT(13)). Bit for bit the pre-Wave-1
 * DAGU_VOTE_WRAP0_AUDIO; the static_assert keeps a rename in KonaClkTable.h from dropping one. */
constexpr UINT32 kGccAudioBits =
    QCOM_GCC_VOTE_WRAP0_FABRIC | QCOM_GCC_VOTE_WRAP0_S1 | QCOM_GCC_VOTE_WRAP0_S3;
static_assert(kGccAudioBits == 0x00002BC0u, "audio wrap0 vote bits drifted");

/* QUPv3 wrap0 SE1 and SE3 (qupv3_se1_i2c / qupv3_se3_i2c), 16 KiB windows. */
constexpr UINT64 kEngineBase[DAGU_AUDIO_AMP_BUS_COUNT] = {0x00984000ull, 0x0098C000ull};
constexpr UINT32 kEngineSize = 0x4000;
/* The address the buses are prepared with; every transfer carries the amplifier's own. */
constexpr UINT8 kDefaultAddress = 0x40u;

/* SDA/SCL per bus, all NORTH and all function 1 (qup1 / qup3). Never GPIO 110/121: those
 * are the hall sensor's. */
struct Pin {
    UINT32 tile;
    UINT32 gpio;
};
constexpr Pin kBusPins[DAGU_AUDIO_AMP_BUS_COUNT][2] = {
    {{QCOM_TLMM_NORTH, 4u}, {QCOM_TLMM_NORTH, 5u}},
    {{QCOM_TLMM_NORTH, 119u}, {QCOM_TLMM_NORTH, 120u}},
};
constexpr UINT32 kQupFunc = 1u;

/* Reset lines live on three different tiles (see the board table in s0-facts.md 2.2). */
struct AmpReset {
    UINT32 tile;
    UINT32 gpio;
};
constexpr AmpReset kReset[DAGU_AUDIO_AMP_COUNT] = {
    {QCOM_TLMM_NORTH, 6u},
    {QCOM_TLMM_SOUTH, 62u},
    {QCOM_TLMM_NORTH, 78u},
    {QCOM_TLMM_WEST, 144u},
};

constexpr UINT32 kResetLowUs = 5000;   /* reset held low */
constexpr UINT32 kResetHighUs = 15000; /* release settling time */
constexpr UINT32 kWordTimeoutUs = 10000;
/* Phase C: the amplifier's own power-up/down handshake, not an I2C deadline. */
constexpr UINT32 kPowerHandshakeUs = 50000;
constexpr UINT32 kPowerPollUs = 100;

struct BusRuntime {
    QcomGeniI2cBus bus;
    DaguMmioWindow se;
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

/* The engine as the shared GENI core wants it: one injected read and one injected write over the
 * window this call owns. DaguMmio owns the barrier and the bounds check. */
UINT32 ioRead(VOID *ctx, UINT32 reg)
{
    return daguMmioRd32(static_cast<const DaguMmioWindow *>(ctx), reg);
}

VOID ioWrite(VOID *ctx, UINT32 reg, UINT32 value)
{
    daguMmioWr32(static_cast<const DaguMmioWindow *>(ctx), reg, value);
}

/* QcomGeniI2cBus's poll delay: the bus owns the loop and the cancel->abort recovery. */
VOID delayUs(UINT32 us) { IODelay(us); }

/* One I2C line: function 1 (qup), no pull, 2 mA, input (the engine drives the pad). A pin
 * the boot loader already muxed off GPIO is left as found; a pin on a third function is
 * reported and left alone, since the bus will then stay silent and the survey records it.
 * QcomTlmm writes ctl[9:0] only, so the egpio/reserved state above bit 9 survives. */
BOOL muxPin(const Pin &pin)
{
    UINT32 ctl = 0u;
    if (qcomTlmmReadCtl(pin.tile, pin.gpio, &ctl) == FALSE) return false;
    const UINT32 func = (ctl & QCOM_TLMM_CFG_FUNC_MASK) >> QCOM_TLMM_CFG_FUNC_SHIFT;
    BOOL usable = true;
    if (func == 0u) {
        if (qcomTlmmConfig(pin.tile, pin.gpio, kQupFunc, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_2MA,
                           FALSE) == FALSE) {
            return false;
        }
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
    return usable;
}

/* Reset is active-high on this board: drive the pad low for 5 ms, then high and let the
 * amplifier settle for 15 ms before the first transfer. The line is left high (released). */
BOOL pulseReset(UINT32 index)
{
    const AmpReset &reset = kReset[index];
    /* Function 0 (plain GPIO), no pull, 2 mA, output enable. */
    if (qcomTlmmConfig(reset.tile, reset.gpio, 0u, QCOM_TLMM_PULL_NONE, QCOM_TLMM_DRV_2MA, TRUE) ==
        FALSE) {
        return false;
    }
    /* The latch is written while the pad is driven: low first, so the amplifier sees the full
     * reset pulse, then high to release it. */
    if (qcomTlmmSetOut(reset.tile, reset.gpio, FALSE) == FALSE) return false;
    IODelay(kResetLowUs);
    if (qcomTlmmSetOut(reset.tile, reset.gpio, TRUE) == FALSE) return false;
    IODelay(kResetHighUs);
    LOG_DEBUG(TAG_AUDIO, AUDIO_AMP, "reset gpio %u pulsed low %u us, high %u us\n",
              (unsigned)reset.gpio, (unsigned)kResetLowUs, (unsigned)kResetHighUs);
    return true;
}

/* Votes the QUPv3 wrap0 branches in (they may have been gated off by whatever ran before),
 * leaving every other bit in the register alone: qcomGccVoteSet() is set-only, so a neighbour's
 * engine cannot be stopped from here. The readback is checked, because a vote register that is
 * clock-gated reads back 0. */
BOOL voteClocks()
{
    UINT32 readback = 0u;
    if (qcomGccVoteSet(kGccVote, kGccAudioBits, &readback) == FALSE) {
        LOG_ERROR(TAG_AUDIO, AUDIO_AMP, "wrap0 vote short: wanted 0x%x read 0x%x\n",
                  (unsigned)kGccAudioBits, (unsigned)readback);
        return false;
    }
    return true;
}

/* Maps one engine, records what the boot loader left behind (reads only), applies the SM8250
 * 400 kHz fallback only when the timing reads back as unset -- QcomGeniI2cBus does that now --
 * then prepares FIFO mode. When the engine does not report the I2C protocol (or GENI_IF_DISABLE is
 * set) nothing is written: the bus is recorded and skipped, which is the whole safety contract of
 * this file. */
BOOL prepareEngine(BusRuntime &runtime, UINT32 index, DaguAudioAmpBusInfo *info)
{
    if (daguMmioMapOnce(&runtime.se, kEngineBase[index], kEngineSize, DAGU_MMIO_CACHE_INHIBIT) ==
        FALSE) {
        return false;
    }
    info->base = kEngineBase[index];
    info->fw_rev = daguMmioRd32(&runtime.se, SE_GENI_FW_REVISION);
    info->if_dis = daguMmioRd32(&runtime.se, SE_GENI_IF_DISABLE);
    info->scl_raw = daguMmioRd32(&runtime.se, SE_I2C_SCL_COUNTERS);

    const UINT32 proto = qcomGeniSeProtoFromRevision(info->fw_rev);
    const UINT32 clock = daguMmioRd32(&runtime.se, SE_GENI_SER_M_CLK_CFG);
    /* The same word qcom_i2c_bus_init() would report; filled even when the bus is skipped. */
    info->proto_clk = (proto << 24) | (clock & 0xFFFFFFu);
    if (proto != QCOM_GENI_PROTO_I2C || (info->if_dis & 1u) != 0u) {
        info->prepared = false;
        LOG_WARN(TAG_AUDIO, AUDIO_AMP,
                 "bus %u engine not I2C (fw=0x%x proto=%u if_dis=0x%x scl=0x%x); skipped\n",
                 (unsigned)index, (unsigned)info->fw_rev, (unsigned)proto,
                 (unsigned)info->if_dis, (unsigned)info->scl_raw);
        return false;
    }

    const QcomGeniIo io = {&runtime.se, ioRead, ioWrite};
    QcomGeniI2cBusConfig config = QCOM_I2C_BUS_CONFIG_INIT;
    config.address = kDefaultAddress;
    config.timeoutUs = kWordTimeoutUs;
    config.udelay = delayUs;
    const INT32 rc = qcom_i2c_bus_init(&runtime.bus, &io, &config);
    info->proto_clk = runtime.bus.protoClock;
    info->prepared = rc == QCOM_I2C_OK;
    if (!info->prepared) {
        LOG_WARN(TAG_AUDIO, AUDIO_AMP, "bus %u GENI prepare failed rc=%d (cfg=0x%x if_dis=0x%x)\n",
                 (unsigned)index, (INT32)rc, (unsigned)info->proto_clk, (unsigned)info->if_dis);
    }
    return info->prepared;
}

/* Removes one engine's mapping again: the buses of a call are mapped only while that call runs. */
void unmapWindow(BusRuntime &runtime) { daguMmioUnmap(&runtime.se); }

/* One 4-byte big-endian register read: the command phase writes {reg[31:24]..reg[7:0]}
 * holding the stop condition, the read phase clocks 4 value bytes back. */
BOOL readRegister(BusRuntime &runtime, UINT8 address, UINT32 reg, UINT32 *value)
{
    UINT8 command[4];
    UINT8 data[4] = {0u, 0u, 0u, 0u};
    dagu_cs35l41_be32_encode(command, reg);
    if (qcom_i2c_write_read(&runtime.bus, address, command, 4u, data, 4u) != QCOM_I2C_OK) {
        return false;
    }
    *value = dagu_cs35l41_be32_decode(data);
    return true;
}

/* One 8-byte big-endian register write: {reg[31:24]..reg[7:0], value[31:24]..value[7:0]}. */
BOOL writeRegister(BusRuntime &runtime, UINT8 address, UINT32 reg, UINT32 value)
{
    UINT8 frame[8];
    dagu_cs35l41_be32_encode(frame, reg);
    dagu_cs35l41_be32_encode(frame + 4, value);
    return qcom_i2c_write_raw(&runtime.bus, address, frame, 8u) == QCOM_I2C_OK;
}

/* ---- CS35L41 Halo DSP I2C callbacks (DaguCs35l41DspIo) --------------------------------
 * The loader's chunk writes are {be32(reg), data[len]} with len <= 4080, so one frame is
 * at most 4084 bytes. The frame is file-scope (not on the 16 KiB kernel stack) and the
 * lock serialises only the frame build + single transfer; the bus owns the per-SE lock. */
struct DspIoContext {
    BusRuntime *runtime;
    UINT8 address;
};

/* 480 B is divisible by both 12 (XM/YM packed) and 20 (PM packed) and completes in ~11 ms at
 * 400 kHz I2C (~44 ms at 100 kHz), staying well inside kDspBlockTimeoutUs (100 ms) without
 * pinning a CPU core for ~92 ms per transfer as a 4080 B write would. */
constexpr UINT32 kDspI2cSubChunkBytes = 480u;
constexpr UINT32 kDspBlockTimeoutUs = 100000u;
constexpr UINT32 kDspFrameBytes = 4u + kDspI2cSubChunkBytes; /* 484 */
UINT8 gDspFrame[kDspFrameBytes];
DaguMmioLock gDspFrameLock = DAGU_MMIO_LOCK_INIT;

BOOL dspIoRead32(VOID *ctx, UINT32 reg, UINT32 *value)
{
    DspIoContext *context = static_cast<DspIoContext *>(ctx);
    if (context == nullptr || context->runtime == nullptr || value == nullptr) return false;
    return readRegister(*context->runtime, context->address, reg, value) ? TRUE : FALSE;
}

BOOL dspIoWrite32(VOID *ctx, UINT32 reg, UINT32 value)
{
    DspIoContext *context = static_cast<DspIoContext *>(ctx);
    if (context == nullptr || context->runtime == nullptr) return false;
    return writeRegister(*context->runtime, context->address, reg, value) ? TRUE : FALSE;
}

BOOL dspIoWriteBlock(VOID *ctx, UINT32 reg, const UINT8 *data, UINT32 len)
{
    DspIoContext *context = static_cast<DspIoContext *>(ctx);
    if (context == nullptr || context->runtime == nullptr || data == nullptr || len == 0u ||
        len > DAGU_CS35L41_DSP_BLOCK_MAX_BYTES) {
        return false;
    }

    UINT32 curReg = reg;
    const UINT8 *curData = data;
    UINT32 remain = len;
    UINT32 subChunks = 0u;

    while (remain > 0u) {
        const UINT32 subLen = (remain > kDspI2cSubChunkBytes) ? kDspI2cSubChunkBytes : remain;
        daguMmioLockAcquire(&gDspFrameLock);
        dagu_cs35l41_be32_encode(gDspFrame, curReg);
        for (UINT32 i = 0u; i < subLen; ++i) gDspFrame[4u + i] = curData[i];
        const UINT32 savedTimeoutUs = context->runtime->bus.timeoutUs;
        context->runtime->bus.timeoutUs = kDspBlockTimeoutUs;
        const INT32 rc =
            qcom_i2c_write_raw(&context->runtime->bus, context->address, gDspFrame, 4u + subLen);
        context->runtime->bus.timeoutUs = savedTimeoutUs;
        daguMmioLockRelease(&gDspFrameLock);
        if (rc != QCOM_I2C_OK) return FALSE;

        curReg += subLen;
        curData += subLen;
        remain -= subLen;
        subChunks++;
        if (remain > 0u && (subChunks & 3u) == 0u) {
            IOSleep(1u);
        }
    }
    return TRUE;
}

VOID dspIoDelayUs(VOID *ctx, UINT32 us)
{
    (void)ctx;
    IODelay(us);
}

VOID dspIoSleepMs(VOID *ctx, UINT32 ms)
{
    (void)ctx;
    IOSleep(ms);
}

void makeDspIo(DspIoContext *context, DaguCs35l41DspIo *io)
{
    io->ctx = context;
    io->read32 = dspIoRead32;
    io->write32 = dspIoWrite32;
    io->writeBlock = dspIoWriteBlock;
    io->delayUs = dspIoDelayUs;
    io->sleepMs = dspIoSleepMs;
}

/* The two engines of one call, mapped only while that call runs. */
struct BusSet {
    BusRuntime runtime[DAGU_AUDIO_AMP_BUS_COUNT];
    BOOL open[DAGU_AUDIO_AMP_BUS_COUNT];
};

/* Muxes and prepares one bus at most once per call, with the same bounded attempt as the
 * survey; a bus that does not report the I2C firmware is left unmapped and recorded. */
BOOL ensureBus(BusSet &set, UINT32 bus)
{
    if (set.open[bus]) return true;
    DaguAudioAmpBusInfo info = {kEngineBase[bus], false, 0u, 0u, 0u, 0u};
    if (!muxPin(kBusPins[bus][0]) || !muxPin(kBusPins[bus][1])) {
        LOG_WARN(TAG_AUDIO, AUDIO_AMP, "bus %u pins not on qup; amplifier may stay silent\n",
                 (unsigned)bus);
    }
    if (!prepareEngine(set.runtime[bus], bus, &info)) {
        unmapWindow(set.runtime[bus]);
        return false;
    }
    set.open[bus] = true;
    return true;
}

void closeBuses(BusSet &set)
{
    for (UINT32 bus = 0; bus < DAGU_AUDIO_AMP_BUS_COUNT; ++bus) {
        if (!set.open[bus]) continue;
        unmapWindow(set.runtime[bus]);
        set.open[bus] = false;
    }
}

/* What a program run learned about the chip beyond "the transfers worked". */
struct ProgramResult {
    UINT32 irq1;   /* last IRQ1_STATUS1 read by the program */
    BOOL saw_irq1; /* the program did read IRQ1_STATUS1 */
};

/* Walks one DaguCs35l41Step program over the real transfers. UPDATE is a read-modify-write of
 * (value & mask); IRQ1_STATUS1 is write-1-to-clear, so it is never read back before a clear. */
BOOL runProgram(BusRuntime &runtime, UINT8 address, const DaguCs35l41Step *steps, UINT32 count,
                ProgramResult *result)
{
    for (UINT32 i = 0; i < count; ++i) {
        const DaguCs35l41Step &step = steps[i];
        switch (step.op) {
        case DAGU_CS35L41_OP_WRITE:
            if (!writeRegister(runtime, address, step.reg, step.value)) return false;
            break;
        case DAGU_CS35L41_OP_READ: {
            UINT32 value = 0u;
            if (!readRegister(runtime, address, step.reg, &value)) return false;
            if (step.reg == DAGU_CS35L41_REG_IRQ1_STATUS1) {
                result->irq1 = value;
                result->saw_irq1 = true;
            }
            break;
        }
        case DAGU_CS35L41_OP_UPDATE: {
            /* Status registers latch: a read-modify-write would echo a live flag back. */
            if (step.reg == DAGU_CS35L41_REG_IRQ1_STATUS1) {
                if (!writeRegister(runtime, address, step.reg,
                                   step.value & step.mask)) {
                    return false;
                }
                break;
            }
            if (step.mask == 0xFFFFFFFFu) {
                if (!writeRegister(runtime, address, step.reg, step.value)) return false;
                break;
            }
            UINT32 value = 0u;
            if (!readRegister(runtime, address, step.reg, &value)) return false;
            if (!writeRegister(runtime, address, step.reg,
                               (value & ~step.mask) | (step.value & step.mask))) {
                return false;
            }
            break;
        }
        case DAGU_CS35L41_OP_DELAY_MS:
            IODelay(step.value * 1000u);
            break;
        default:
            return false;
        }
    }
    return true;
}

/* Polls IRQ1_STATUS1 for one of `bits` (PUP_DONE or PDN_DONE) for at most 50 ms. *last keeps
 * the last value read, and TRUE is returned as soon as the bit is seen. */
BOOL waitIrq1Bit(BusRuntime &runtime, UINT8 address, UINT32 bits, UINT32 *last)
{
    UINT32 value = 0u;
    for (UINT32 us = 0; us <= kPowerHandshakeUs; us += kPowerPollUs) {
        if (!readRegister(runtime, address, DAGU_CS35L41_REG_IRQ1_STATUS1, &value)) return false;
        if ((value & bits) != 0u) {
            *last = value;
            return true;
        }
        IODelay(kPowerPollUs);
    }
    *last = value;
    return false;
}

/* Snapshots the registers a field log needs; a read that fails leaves the value zero. */
void readChipRegisters(BusRuntime &runtime, UINT8 address, DaguAudioAmpChipState *chip)
{
    (void)readRegister(runtime, address, DAGU_CS35L41_REG_PWR_CTRL1, &chip->pwr_ctrl1);
    (void)readRegister(runtime, address, DAGU_CS35L41_REG_IRQ1_STATUS1, &chip->irq1_st1);
    (void)readRegister(runtime, address, DAGU_CS35L41_REG_PLL_CLK_CTRL, &chip->pll_ctrl);
    (void)readRegister(runtime, address, DAGU_CS35L41_REG_SP_FORMAT, &chip->sp_fmt);
    (void)readRegister(runtime, address, DAGU_CS35L41_REG_SP_FRAME_RX_SLOT, &chip->rx_slot_reg);
    (void)readRegister(runtime, address, DAGU_CS35L41_REG_AMP_DIG_VOL_CTRL, &chip->vol_reg);
}


/* Reads DEVID and REVID for every amplifier on one prepared bus. The first transfer of a
 * dead bus fails within the bounded timeout, so the second one is still attempted (it may
 * be the only chip that is actually soldered) and the survey then moves on. */
void surveyBus(UINT32 bus, BOOL pulse_reset, DaguAudioAmpSurvey *survey)
{
    BusRuntime runtime = {};
    if (!prepareEngine(runtime, bus, &survey->bus[bus])) {
        unmapWindow(runtime);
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
                     (unsigned)runtime.bus.eng.error, (unsigned)runtime.bus.eng.errorStatus);
            continue;
        }
        amp->rc = 0;
        amp->devid = devid;
        amp->present = dagu_cs35l41_devid_valid(devid);
        if (!readRegister(runtime, amp->addr, DAGU_CS35L41_REG_REVID, &revid)) {
            amp->rc = -1;
            LOG_WARN(TAG_AUDIO, AUDIO_AMP, "%s REVID read failed err=%u/0x%x\n", amp->name,
                     (unsigned)runtime.bus.eng.error, (unsigned)runtime.bus.eng.errorStatus);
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
              (unsigned)survey->bus[bus].scl_raw, (unsigned)runtime.bus.eng.error,
              (unsigned)runtime.bus.eng.errorStatus, (unsigned)runtime.bus.eng.timeouts);
    unmapWindow(runtime);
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

/* ---- Phase C: Tertiary TDM power-up / power-down / register dump ------------------------- */

namespace {

/* TAG_AUDIO may already carry the ADSP/HAL/DMIC bits: add this collector's bit at
 * INFO/WARN/ERROR instead of replacing the module mask, exactly as the survey does. */
void enableAmpMasks()
{
    const UINT64 ampBit = DEBUGUTIL_SUB_BIT(AUDIO_AMP);
    DebugUtil::SetMask(TAG_AUDIO, LVL_I, DebugUtil::GetMask(TAG_AUDIO, LVL_I) | ampBit);
    DebugUtil::SetMask(TAG_AUDIO, LVL_W, DebugUtil::GetMask(TAG_AUDIO, LVL_W) | ampBit);
    DebugUtil::SetMask(TAG_AUDIO, LVL_E, DebugUtil::GetMask(TAG_AUDIO, LVL_E) | ampBit);
    DebugUtil::ApplyBootArgs(TAG_AUDIO, MASK_ALL);
}

/* Board identity plus a zeroed observation record; also drops any stale globals from the
 * previous play call so a failed chip cannot look enabled. */
void initChipState(DaguAudioAmpChipState *chip, UINT32 index)
{
    chip->name = gSurvey.amp[index].name;
    chip->bus = gSurvey.amp[index].bus;
    chip->addr = gSurvey.amp[index].addr;
    chip->rx_slot = 0u;
    chip->enabled = false;
    chip->pup_done = false;
    chip->rc = DAGU_AUDIO_AMP_OK;
    chip->pwr_ctrl1 = 0u;
    chip->irq1_st1 = 0u;
    chip->pll_ctrl = 0u;
    chip->sp_fmt = 0u;
    chip->rx_slot_reg = 0u;
    chip->vol_reg = 0u;
}

void initPlayState(DaguAudioAmpPlayState *state, UINT32 amp_mask, INT32 gain_db,
                   BOOL invert_fsync)
{
    state->requested_mask = amp_mask & 0xFu;
    state->active_mask = 0u;
    state->gain_db = gain_db;
    state->invert_fsync = invert_fsync;
    state->bclk_hz = DAGU_CS35L41_BCLK_6144K;
    for (UINT32 index = 0; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        initChipState(&state->chip[index], index);
    }
}

void copyPlayState(DaguAudioAmpPlayState *destination, const DaguAudioAmpPlayState *source)
{
    destination->requested_mask = source->requested_mask;
    destination->active_mask = source->active_mask;
    destination->gain_db = source->gain_db;
    destination->invert_fsync = source->invert_fsync;
    destination->bclk_hz = source->bclk_hz;
    for (UINT32 index = 0; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        destination->chip[index] = source->chip[index];
    }
}

/* One amplifier: TDM init, then the pup patch and GLOBAL_EN, then up to 50 ms of PUP_DONE
 * polling, then the register read-back the caller logs. Never retried: a chip that does not
 * answer is reported as ERR_BUS, one that answers but never finishes as ERR_PUP. */
INT32 powerUpChip(BusSet &set, UINT32 index, UINT8 slot, INT32 gain_db, BOOL invert_fsync,
                  DaguAudioAmpChipState *chip)
{
    DaguCs35l41TdmConfig config;
    config.rx_slot = slot;
    config.gain_db = gain_db;
    config.invert_fsync = invert_fsync;
    config.bclk_hz = DAGU_CS35L41_BCLK_6144K;

    const UINT32 bus = chip->bus;
    if (!ensureBus(set, bus)) return DAGU_AUDIO_AMP_ERR_BUS;
    BusRuntime &runtime = set.runtime[bus];

    DaguCs35l41Step steps[DAGU_CS35L41_MAX_STEPS];
    ProgramResult result = {0u, false};

    UINT32 count = dagu_cs35l41_build_tdm_init(&config, steps, DAGU_CS35L41_MAX_STEPS);
    if (!runProgram(runtime, chip->addr, steps, count, &result)) return DAGU_AUDIO_AMP_ERR_BUS;

    /* Lazy Halo DSP load: after TDM init (which already selected the verified ASPRX1
     * bypass) and before the amplifier is powered up. Non-fatal: any loader failure has
     * already forced DAC_PCM1_SRC back to 0x08 and the normal power-up proceeds in bypass. */
    if ((dagu_cs35l41_dsp_get_policy_mask() & BIT(index)) != 0u) {
        DspIoContext dspContext = {&runtime, chip->addr};
        DaguCs35l41DspIo dspIo;
        makeDspIo(&dspContext, &dspIo);
        (void)dagu_cs35l41_dsp_ensure_running(index, &dspIo);
    }

    count = dagu_cs35l41_build_power_up(&config, steps, DAGU_CS35L41_MAX_STEPS);
    if (!runProgram(runtime, chip->addr, steps, count, &result)) return DAGU_AUDIO_AMP_ERR_BUS;

    UINT32 irq1 = result.saw_irq1 ? result.irq1 : 0u;
    if ((irq1 & DAGU_CS35L41_IRQ1_PUP_DONE) == 0u) {
        (void)waitIrq1Bit(runtime, chip->addr, DAGU_CS35L41_IRQ1_PUP_DONE, &irq1);
    }
    /* build_power_up ends with write(IRQ1_STATUS1, PUP_DONE): bit 24 is W1C, so the chip has
     * already cleared the very bit this sequence just observed. The read-back below can never
     * see it again (Phase C read PUP_DONE from the sequence, then judged it from the cleared
     * re-read and reported ERR_PUP forever), so latch it across the read-back. */
    const BOOL sawPup = (irq1 & DAGU_CS35L41_IRQ1_PUP_DONE) != 0u;
    readChipRegisters(runtime, chip->addr, chip);
    chip->irq1_st1 |= (irq1 & DAGU_CS35L41_IRQ1_PUP_DONE);

    chip->rx_slot = slot;
    chip->enabled = (chip->pwr_ctrl1 & DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN) != 0u;
    chip->pup_done = sawPup || ((chip->irq1_st1 & DAGU_CS35L41_IRQ1_PUP_DONE) != 0u);
    if (!sawPup) {
        LOG_WARN(TAG_AUDIO, AUDIO_AMP,
                 "%s no PUP_DONE in sequence irq1=0x%08x pwr1=0x%08x irq1_st1=0x%08x\n",
                 chip->name, (unsigned)irq1, (unsigned)chip->pwr_ctrl1,
                 (unsigned)chip->irq1_st1);
    }
    if (!chip->pup_done) return DAGU_AUDIO_AMP_ERR_PUP;
    return DAGU_AUDIO_AMP_OK;
}

/* One amplifier: mute, fade, GLOBAL_EN off, pdn patch, ASP RX1 off, then PDN_DONE. A chip whose
 * GLOBAL_EN already reads back clear is still "off" even if the latch bit did not survive. */
INT32 powerDownChip(BusSet &set, UINT32 index)
{
    const DaguCs35l41Info *info = &gSurvey.amp[index]; /* name / bus / address only */
    DaguCs35l41TdmConfig config;
    config.rx_slot = (UINT8)index;
    config.gain_db = DAGU_CS35L41_SAFE_GAIN_DB;
    config.invert_fsync = true;
    config.bclk_hz = DAGU_CS35L41_BCLK_6144K;

    const UINT32 bus = info->bus;
    if (!ensureBus(set, bus)) return DAGU_AUDIO_AMP_ERR_BUS;
    BusRuntime &runtime = set.runtime[bus];

    /* Keep the loaded firmware across playback sessions: pause the Halo core before the
     * existing mute/power-down program cuts the amplifier. */
    {
        DspIoContext dspContext = {&runtime, info->addr};
        DaguCs35l41DspIo dspIo;
        makeDspIo(&dspContext, &dspIo);
        dagu_cs35l41_dsp_pause_if_running(index, &dspIo);
    }

    DaguCs35l41Step steps[DAGU_CS35L41_MAX_STEPS];
    ProgramResult result = {0u, false};
    const UINT32 count = dagu_cs35l41_build_power_down(&config, steps, DAGU_CS35L41_MAX_STEPS);
    if (!runProgram(runtime, info->addr, steps, count, &result)) return DAGU_AUDIO_AMP_ERR_BUS;

    UINT32 irq1 = result.saw_irq1 ? result.irq1 : 0u;
    UINT32 pwr1 = 0u;
    if ((irq1 & DAGU_CS35L41_IRQ1_PDN_DONE) == 0u) {
        (void)waitIrq1Bit(runtime, info->addr, DAGU_CS35L41_IRQ1_PDN_DONE, &irq1);
    }
    (void)readRegister(runtime, info->addr, DAGU_CS35L41_REG_PWR_CTRL1, &pwr1);
    const BOOL off = ((irq1 & DAGU_CS35L41_IRQ1_PDN_DONE) != 0u) ||
                     ((pwr1 & DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN) == 0u);
    LOG_DEBUG(TAG_AUDIO, AUDIO_AMP, "%s power-down irq1=0x%08x pwr1=0x%08x %s\n", info->name,
              (unsigned)irq1, (unsigned)pwr1, off ? "off" : "PDN_DONE missing");
    return off ? DAGU_AUDIO_AMP_OK : DAGU_AUDIO_AMP_ERR_PDN;
}

/* Read-only read-back of one amplifier's key registers. */
INT32 dumpChip(BusSet &set, DaguAudioAmpChipState *chip)
{
    const UINT32 bus = chip->bus;
    if (!ensureBus(set, bus)) return DAGU_AUDIO_AMP_ERR_BUS;
    BusRuntime &runtime = set.runtime[bus];

    UINT32 devid = 0u;
    if (!readRegister(runtime, chip->addr, DAGU_CS35L41_REG_DEVID, &devid)) {
        return DAGU_AUDIO_AMP_ERR_BUS;
    }
    if (!dagu_cs35l41_devid_valid(devid)) return DAGU_AUDIO_AMP_ERR_BUS;
    readChipRegisters(runtime, chip->addr, chip);
    chip->rx_slot = (UINT8)(chip->rx_slot_reg & DAGU_CS35L41_SP_FRAME_RX_SLOT_MASK);
    chip->enabled = (chip->pwr_ctrl1 & DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN) != 0u;
    chip->pup_done = (chip->irq1_st1 & DAGU_CS35L41_IRQ1_PUP_DONE) != 0u;
    return DAGU_AUDIO_AMP_OK;
}

}  // namespace

extern "C" INT32 dagu_audio_amp_power_up(UINT32 amp_mask, const UINT8 slots[4], INT32 gain_db,
                                         BOOL invert_fsync, DaguAudioAmpPlayState *out)
{
    enableAmpMasks();
    /* The bus, pin and clock setup lives in the survey; reuse its bounded preparation. */
    if (!gSurvey.probed) dagu_audio_amp_probe_run(false, nullptr);

    DaguAudioAmpPlayState state;
    initPlayState(&state, amp_mask, gain_db, invert_fsync);
    if (state.requested_mask == 0u) {
        LOG_WARN(TAG_AUDIO, AUDIO_AMP, "power-up with an empty amp mask\n");
        if (out) copyPlayState(out, &state);
        return DAGU_AUDIO_AMP_ERR_ARGS;
    }
    if (!voteClocks()) {
        LOG_ERROR(TAG_AUDIO, AUDIO_AMP, "gcc window map failed; I2C engines may stay gated\n");
    }

    BusSet set = {};
    INT32 rc = DAGU_AUDIO_AMP_OK;
    for (UINT32 index = 0; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        DaguAudioAmpChipState *chip = &state.chip[index];
        if ((state.requested_mask & BIT(index)) == 0u) {
            /* Not selected: nothing writes GLOBAL_EN, the chip stays powered down. */
            LOG_DEBUG(TAG_AUDIO, AUDIO_AMP, "%s not selected; left powered down\n", chip->name);
            continue;
        }
        const UINT8 slot = slots ? slots[index] : (UINT8)index;
        const INT32 chipRc = powerUpChip(set, index, slot, gain_db, invert_fsync, chip);
        chip->rc = chipRc;
        if (chipRc == DAGU_AUDIO_AMP_OK) {
            state.active_mask |= BIT(index);
            LOG_DEBUG(TAG_AUDIO, AUDIO_AMP,
                      "%s slot=%u pwr1=0x%08x irq1=0x%08x pll=0x%08x sp_fmt=0x%08x "
                      "rx_slot=0x%08x vol=0x%08x\n",
                      chip->name, (unsigned)chip->rx_slot, (unsigned)chip->pwr_ctrl1,
                      (unsigned)chip->irq1_st1, (unsigned)chip->pll_ctrl,
                      (unsigned)chip->sp_fmt, (unsigned)chip->rx_slot_reg,
                      (unsigned)chip->vol_reg);
            if ((chip->irq1_st1 & DAGU_CS35L41_IRQ1_ERR_MASK) != 0u) {
                LOG_WARN(TAG_AUDIO, AUDIO_AMP, "%s protection flags 0x%08x\n", chip->name,
                         (unsigned)(chip->irq1_st1 & DAGU_CS35L41_IRQ1_ERR_MASK));
            }
        } else if (rc == DAGU_AUDIO_AMP_OK) {
            rc = chipRc;
        }
    }
    closeBuses(set);

    LOG_INFO(TAG_AUDIO, AUDIO_AMP, "TDM power-up mask=0x%x active=0x%x gain=%d dB fsync_inv=%d "
                                   "bclk=%u rc=%d\n",
             (unsigned)state.requested_mask, (unsigned)state.active_mask, (int)state.gain_db,
             state.invert_fsync ? 1 : 0, (unsigned)state.bclk_hz, (int)rc);
    if (out) copyPlayState(out, &state);
    return rc;
}

extern "C" INT32 dagu_audio_amp_power_down(UINT32 amp_mask)
{
    enableAmpMasks();
    if (!gSurvey.probed) dagu_audio_amp_probe_run(false, nullptr);

    /* Mask 0 means "all four", the default the console's power-off path uses. */
    const UINT32 requested = (amp_mask & 0xFu) ? (amp_mask & 0xFu) : 0xFu;
    if (!voteClocks()) {
        LOG_ERROR(TAG_AUDIO, AUDIO_AMP, "gcc window map failed; I2C engines may stay gated\n");
    }

    BusSet set = {};
    UINT32 offMask = 0u;
    INT32 rc = DAGU_AUDIO_AMP_OK;
    for (UINT32 index = 0; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        if ((requested & BIT(index)) == 0u) continue;
        const INT32 chipRc = powerDownChip(set, index);
        if (chipRc == DAGU_AUDIO_AMP_OK) {
            offMask |= BIT(index);
        } else if (rc == DAGU_AUDIO_AMP_OK) {
            rc = chipRc;
        }
    }
    closeBuses(set);

    LOG_INFO(TAG_AUDIO, AUDIO_AMP, "TDM power-down mask=0x%x off=0x%x rc=%d\n",
             (unsigned)requested, (unsigned)offMask, (int)rc);
    return rc;
}

extern "C" INT32 dagu_audio_amp_dump_regs(DaguAudioAmpPlayState *out)
{
    enableAmpMasks();
    if (!gSurvey.probed) dagu_audio_amp_probe_run(false, nullptr);

    DaguAudioAmpPlayState state;
    initPlayState(&state, 0u, 0, false);
    if (!voteClocks()) {
        LOG_ERROR(TAG_AUDIO, AUDIO_AMP, "gcc window map failed; I2C engines may stay gated\n");
    }

    BusSet set = {};
    for (UINT32 index = 0; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        DaguAudioAmpChipState *chip = &state.chip[index];
        chip->rc = dumpChip(set, chip);
        if (chip->rc == DAGU_AUDIO_AMP_OK) {
            state.active_mask |= BIT(index);
            LOG_DEBUG(TAG_AUDIO, AUDIO_AMP,
                      "%s dump slot=%u pwr1=0x%08x irq1=0x%08x pll=0x%08x sp_fmt=0x%08x "
                      "rx_slot=0x%08x vol=0x%08x\n",
                      chip->name, (unsigned)chip->rx_slot, (unsigned)chip->pwr_ctrl1,
                      (unsigned)chip->irq1_st1, (unsigned)chip->pll_ctrl, (unsigned)chip->sp_fmt,
                      (unsigned)chip->rx_slot_reg, (unsigned)chip->vol_reg);
        } else {
            LOG_WARN(TAG_AUDIO, AUDIO_AMP, "%s dump failed rc=%d\n", chip->name, (int)chip->rc);
        }
    }
    closeBuses(set);

    LOG_INFO(TAG_AUDIO, AUDIO_AMP, "TDM regs active=0x%x BR=%d BL=%d TL=%d TR=%d\n",
             (unsigned)state.active_mask, state.chip[0].enabled ? 1 : 0,
             state.chip[1].enabled ? 1 : 0, state.chip[2].enabled ? 1 : 0,
             state.chip[3].enabled ? 1 : 0);
    if (out) copyPlayState(out, &state);
    return (state.active_mask != 0u) ? DAGU_AUDIO_AMP_OK : DAGU_AUDIO_AMP_ERR_BUS;
}

/* ---- Halo DSP console helpers: open the same BusSet/ensureBus the probe uses -------------- */

extern "C" INT32 dagu_audio_amp_dsp_reset(UINT32 amp_mask)
{
    enableAmpMasks();
    const UINT32 requested = (amp_mask & 0xFu) ? (amp_mask & 0xFu) : 0xFu;
    if (!gSurvey.probed) dagu_audio_amp_probe_run(false, nullptr);
    if (!voteClocks()) {
        LOG_ERROR(TAG_AUDIO, AUDIO_AMP, "gcc window map failed; I2C engines may stay gated\n");
    }

    BusSet set = {};
    INT32 rc = DAGU_AUDIO_AMP_OK;
    for (UINT32 index = 0u; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        if ((requested & BIT(index)) == 0u) continue;
        const DaguCs35l41Info *info = &gSurvey.amp[index];
        if (!ensureBus(set, info->bus)) {
            if (rc == DAGU_AUDIO_AMP_OK) rc = DAGU_AUDIO_AMP_ERR_BUS;
            continue;
        }
        DspIoContext dspContext = {&set.runtime[info->bus], info->addr};
        DaguCs35l41DspIo dspIo;
        makeDspIo(&dspContext, &dspIo);
        const INT32 ampRc = dagu_cs35l41_dsp_stop_amp(index, &dspIo);
        if (ampRc != DAGU_CS35L41_DSP_OK && rc == DAGU_AUDIO_AMP_OK) rc = ampRc;
    }
    closeBuses(set);

    LOG_INFO(TAG_AUDIO, AUDIO_AMP, "DSP reset mask=0x%x rc=%d\n", (unsigned)requested, (int)rc);
    return rc;
}

extern "C" INT32 dagu_audio_amp_dsp_reload(UINT32 amp_mask)
{
    enableAmpMasks();
    const UINT32 requested = (amp_mask & 0xFu) ? (amp_mask & 0xFu) : 0xFu;
    if (!gSurvey.probed) dagu_audio_amp_probe_run(false, nullptr);
    if (!voteClocks()) {
        LOG_ERROR(TAG_AUDIO, AUDIO_AMP, "gcc window map failed; I2C engines may stay gated\n");
    }

    BusSet set = {};
    INT32 rc = DAGU_AUDIO_AMP_OK;
    for (UINT32 index = 0u; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        if ((requested & BIT(index)) == 0u) continue;
        const DaguCs35l41Info *info = &gSurvey.amp[index];
        if (!ensureBus(set, info->bus)) {
            if (rc == DAGU_AUDIO_AMP_OK) rc = DAGU_AUDIO_AMP_ERR_BUS;
            continue;
        }
        DspIoContext dspContext = {&set.runtime[info->bus], info->addr};
        DaguCs35l41DspIo dspIo;
        makeDspIo(&dspContext, &dspIo);
        const INT32 ampRc = dagu_cs35l41_dsp_reload_amp(index, &dspIo);
        if (ampRc != DAGU_CS35L41_DSP_OK && rc == DAGU_AUDIO_AMP_OK) rc = ampRc;
    }
    closeBuses(set);

    LOG_INFO(TAG_AUDIO, AUDIO_AMP, "DSP reload mask=0x%x rc=%d\n", (unsigned)requested, (int)rc);
    return rc;
}

extern "C" INT32 dagu_audio_amp_dsp_refresh_status(DaguCs35l41DspStatus *out)
{
    enableAmpMasks();

    DaguCs35l41DspStatus status;
    dagu_cs35l41_dsp_get_status(&status);
    UINT32 mask = 0u;
    for (UINT32 index = 0u; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        if (status.amp[index].state != DaguCsDspAmpUnloaded) mask |= BIT(index);
    }
    if (mask == 0u) {
        if (out) dagu_cs35l41_dsp_get_status(out);
        return DAGU_AUDIO_AMP_OK;
    }

    if (!voteClocks()) {
        LOG_ERROR(TAG_AUDIO, AUDIO_AMP, "gcc window map failed; I2C engines may stay gated\n");
    }

    BusSet set = {};
    INT32 rc = DAGU_AUDIO_AMP_OK;
    for (UINT32 index = 0u; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        if ((mask & BIT(index)) == 0u) continue;
        const DaguCs35l41Info *info = &gSurvey.amp[index];
        if (!ensureBus(set, info->bus)) {
            if (rc == DAGU_AUDIO_AMP_OK) rc = DAGU_AUDIO_AMP_ERR_BUS;
            continue;
        }
        DspIoContext dspContext = {&set.runtime[info->bus], info->addr};
        DaguCs35l41DspIo dspIo;
        makeDspIo(&dspContext, &dspIo);
        const INT32 ampRc = dagu_cs35l41_dsp_refresh_amp(index, &dspIo);
        if (ampRc != DAGU_CS35L41_DSP_OK && rc == DAGU_AUDIO_AMP_OK) rc = ampRc;
    }
    closeBuses(set);

    if (out) dagu_cs35l41_dsp_get_status(out);
    LOG_INFO(TAG_AUDIO, AUDIO_AMP, "DSP refresh mask=0x%x rc=%d\n", (unsigned)mask, (int)rc);
    return rc;
}

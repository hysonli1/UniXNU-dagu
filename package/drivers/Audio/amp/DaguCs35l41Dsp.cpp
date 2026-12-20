/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* CS35L41 Halo DSP kernel loader: see DaguCs35l41Dsp.h.
 *
 * The pure CSFW/WMFW/WMDR parser and chunk emitters live in DaguCs35l41DspCore.{h,c};
 * this file is the stateful half: one static pack buffer (no heap, no static ctor), the
 * lazy `dagu-audio-amp-dsp` policy, the per-amplifier state machine, the exact Halo
 * cold-load/warm-resume/pause/fallback sequences, and the console command entry points.
 *
 * Every hardware access goes through DaguCs35l41DspIo. The I2C callbacks are implemented
 * in DaguAudioAmpProbe.cpp on top of QcomGeniI2cBus, so this unit stays free of IOKit and
 * can be compiled by the host test harness (without KERNEL the dagu_cat loader returns
 * DAGU_CS35L41_DSP_ERR_NO_LOADER; dagu_cs35l41_dsp_load_image() feeds it from memory).
 *
 * D-019: "types.h" types only, DebugUtil v2 only, no static constructor (all globals are
 * zero-initialised PODs), and no bare kprintf. */
#include "types.h"
#include "DaguCs35l41Dsp.h"
#include "DaguCs35l41DspCore.h"
#include "DaguCs35l41Core.h" /* DAGU_CS35L41_REG_PWR_CTRL1 for reload_amp */

#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)
#include "debug/DebugUtil.h"
#include <pexpert/pexpert.h>

/* patches/xnu/usb-console/dagu-filecat-export.patch: read-only, <= 8192 bytes per call. */
extern "C" INT32 dagu_cat(const CHAR8 *path, CHAR8 *buf, UINTN buflen, UINTN *outlen,
                          UINT64 *filesize, UINT64 offset);

/* DaguAudioAmpProbe.cpp owns the two I2C buses; these two wrappers open them for the
 * console command paths (and are never called from the early boot survey). */
extern "C" INT32 dagu_audio_amp_dsp_reset(UINT32 mask);
extern "C" INT32 dagu_audio_amp_dsp_reload(UINT32 mask);

#define DSP_LOG_WARN(fmt, ...) LOG_WARN(TAG_AUDIO, AUDIO_AMP, fmt, ##__VA_ARGS__)
#define DSP_LOG_INFO(fmt, ...) LOG_INFO(TAG_AUDIO, AUDIO_AMP, fmt, ##__VA_ARGS__)
#define DSP_LOG_DEBUG(fmt, ...) LOG_DEBUG(TAG_AUDIO, AUDIO_AMP, fmt, ##__VA_ARGS__)
#else
#define DSP_LOG_WARN(fmt, ...) do { } while (0)
#define DSP_LOG_INFO(fmt, ...) do { } while (0)
#define DSP_LOG_DEBUG(fmt, ...) do { } while (0)
#endif

namespace {

/* The verified pack is 55,500 bytes; 64 KiB covers it with no heap and no static ctor. */
UINT8 gPackBuf[DAGU_CS35L41_DSP_PACK_MAX_BYTES];

typedef struct {
    BOOL attempted;
    BOOL loaded;
    BOOL empty;
    UINT32 size;
    UINT32 flags;
    INT32 errno;
    INT32 parse_status;
    UINT32 fw_id;
    UINT32 fw_ver;
    DaguCsDspCsfwHeader hdr;
    DaguCsDspWmfwInfo wmfw;
} PackState;

PackState gPack;

typedef struct {
    UINT32 state; /* DaguCs35l41DspAmpState */
    BOOL cal_valid;
    BOOL otp_unpacked; /* factory OTP trims already applied to this chip */
    UINT32 cal_r;
    UINT32 halo_state;
    UINT32 cal_set_status;
    UINT32 cal_r_selected;
    UINT32 dac_src;
    INT32 last_rc;
    UINT32 loads;
    UINT32 resumes;
    UINT32 fallbacks;
} AmpState;

AmpState gAmp[DAGU_CS35L41_DSP_AMP_COUNT];

UINT32 gPolicyMask;
UINT32 gPolicyInit;

/* Active RX sources of the stock Xiaomi k81 tuning, in DSP1_RX1..RX8 order. */
const UINT8 kActiveRxSrc[DAGU_CS35L41_DSP1_RX_SRC_COUNT] = {
    DAGU_CS35L41_DSP_SRC_ASPRX1,  DAGU_CS35L41_DSP_SRC_ASPRX2,
    DAGU_CS35L41_DSP_SRC_VMON,    DAGU_CS35L41_DSP_SRC_IMON,
    DAGU_CS35L41_DSP_SRC_VPMON,   DAGU_CS35L41_DSP_SRC_CLASSH,
    DAGU_CS35L41_DSP_SRC_TEMPMON, DAGU_CS35L41_DSP_SRC_RSVD,
};

/* ------------------------------------------------------------------------- */
/* Policy                                                                    */
/* ------------------------------------------------------------------------- */
VOID policyInitOnce(VOID)
{
    if (__atomic_load_n(&gPolicyInit, __ATOMIC_ACQUIRE) != 0u) return;

    UINT32 value = 0u;
    BOOL specified = false;
#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)
    if (PE_parse_boot_argn("dagu-audio-amp-dsp", &value, (int)sizeof(value)) != 0) {
        specified = true;
    }
#endif
    /* Absent = all four amplifiers enabled (0xF); a present value is the bitmask itself. */
    const UINT32 mask = specified ? (value & DAGU_CS35L41_DSP_POLICY_MASK)
                                  : DAGU_CS35L41_DSP_POLICY_ALL;
    __atomic_store_n(&gPolicyMask, mask, __ATOMIC_RELEASE);
    __atomic_store_n(&gPolicyInit, 1u, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------------------- */
/* Pack parsing / loading                                                    */
/* ------------------------------------------------------------------------- */
VOID packResetFields(VOID)
{
    gPack.loaded = false;
    gPack.empty = false;
    gPack.size = 0u;
    gPack.flags = 0u;
    gPack.errno = 0;
    gPack.parse_status = (INT32)DaguCsDspOk;
    gPack.fw_id = 0u;
    gPack.fw_ver = 0u;
    gPack.hdr = DaguCsDspCsfwHeader{};
    gPack.wmfw = DaguCsDspWmfwInfo{};
}

/* File-scope scratch so parsePack() does not place the ~1.6 KiB DaguCsDspWmfwInfo on the
 * 16 KiB kernel stack. Zero-initialised BSS (no static constructor). */
DaguCsDspWmfwInfo gTmpWmfw;

/* Validates the pack already in gPackBuf and fills gPack on success. */
INT32 parsePack(UINT32 len)
{
    DaguCsDspCsfwHeader hdr;
    DaguCsDspWmfwInfo &info = gTmpWmfw;
    DaguCsDspStatus st;
    UINT32 i;

    st = dagu_cs35l41_dsp_parse_csfw(gPackBuf, len, &hdr);
    if (st == DaguCsDspEmpty) {
        gPack.empty = true;
        gPack.parse_status = (INT32)st;
        gPack.size = len;
        return DAGU_CS35L41_DSP_ERR_EMPTY;
    }
    if (st != DaguCsDspOk) {
        gPack.parse_status = (INT32)st;
        gPack.size = len;
        return DAGU_CS35L41_DSP_ERR_PARSE;
    }
    if ((hdr.flags & DAGU_CS35L41_CSFW_FLAG_FW_BINS) == 0u) {
        /* No WMFW/WMDR payload: nothing a Halo core can load. */
        gPack.parse_status = (INT32)DaguCsDspErrFlags;
        gPack.size = len;
        return DAGU_CS35L41_DSP_ERR_PARSE;
    }

    st = dagu_cs35l41_dsp_parse_wmfw(gPackBuf + hdr.wmfw_off, hdr.wmfw_len, &info);
    if (st != DaguCsDspOk) {
        gPack.parse_status = (INT32)st;
        gPack.size = len;
        return DAGU_CS35L41_DSP_ERR_PARSE;
    }

    /* Every per-amp tuning bin must resolve against the parsed algorithm table before any
     * register is written: a half-validated pack must never be emitted. */
    for (i = 0u; i < DAGU_CS35L41_CSFW_AMP_COUNT; i++) {
        DaguCsDspWmdrInfo wmdr;
        st = dagu_cs35l41_dsp_parse_wmdr(gPackBuf + hdr.bin_off[i], hdr.bin_len[i], &info,
                                         &wmdr);
        if (st != DaguCsDspOk) {
            gPack.parse_status = (INT32)st;
            gPack.size = len;
            return DAGU_CS35L41_DSP_ERR_PARSE;
        }
    }

    /* Calibration controls are derived from the CSPL algorithm; refuse a pack that claims
     * calibration without it instead of writing address 0. */
    if (info.cspl_present == false) {
        for (i = 0u; i < DAGU_CS35L41_CSFW_AMP_COUNT; i++) {
            if (hdr.cal_valid[i]) {
                gPack.parse_status = (INT32)DaguCsDspErrAlg;
                gPack.size = len;
                return DAGU_CS35L41_DSP_ERR_PARSE;
            }
        }
    }

    gPack.hdr = hdr;
    gPack.wmfw = info;
    gPack.loaded = true;
    gPack.empty = false;
    gPack.size = len;
    gPack.flags = hdr.flags;
    gPack.parse_status = (INT32)DaguCsDspOk;
    gPack.fw_id = info.fw_id;
    gPack.fw_ver = info.fw_ver;
    return DAGU_CS35L41_DSP_OK;
}

INT32 loadPackOnce(VOID)
{
    if (gPack.attempted) {
        if (gPack.loaded) return DAGU_CS35L41_DSP_OK;
        if (gPack.empty) return DAGU_CS35L41_DSP_ERR_EMPTY;
        if (gPack.errno != 0) return DAGU_CS35L41_DSP_ERR_IO;
        return DAGU_CS35L41_DSP_ERR_PARSE;
    }

    packResetFields();
    gPack.attempted = true;

#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)
    {
        UINT64 fileSize = 0u;
        UINT64 offset = 0u;
        UINT32 total = 0u;

        while (offset == 0u || offset < fileSize) {
            UINTN outLen = 0u;
            UINT64 sizeNow = 0u;
            UINT32 want = DAGU_CS35L41_DSP_READ_CHUNK_BYTES;
            INT32 rc;

            if (fileSize != 0u) {
                const UINT64 remain = fileSize - offset;
                if (remain < (UINT64)want) want = (UINT32)remain;
            }
            if (total + want > DAGU_CS35L41_DSP_PACK_MAX_BYTES) {
                want = DAGU_CS35L41_DSP_PACK_MAX_BYTES - total;
            }
            if (want == 0u) {
                gPack.parse_status = (INT32)DaguCsDspErrBounds;
                gPack.size = total;
                return DAGU_CS35L41_DSP_ERR_PARSE;
            }

            rc = dagu_cat(DAGU_CS35L41_DSP_FW_PATH, (CHAR8 *)(gPackBuf + total), want, &outLen,
                          &sizeNow, offset);
            if (rc != 0) {
                gPack.errno = rc;
                gPack.size = total;
                gPack.parse_status = (INT32)DaguCsDspErrNull;
                DSP_LOG_WARN("cs35l41 dsp pack read failed path=%s errno=%d\n",
                             DAGU_CS35L41_DSP_FW_PATH, rc);
                return DAGU_CS35L41_DSP_ERR_IO;
            }
            if (offset == 0u) {
                fileSize = sizeNow;
                if (fileSize == 0u) {
                    gPack.parse_status = (INT32)DaguCsDspErrTooShort;
                    gPack.size = 0u;
                    DSP_LOG_WARN("cs35l41 dsp pack is empty\n");
                    return DAGU_CS35L41_DSP_ERR_PARSE;
                }
                if (fileSize > DAGU_CS35L41_DSP_PACK_MAX_BYTES) {
                    gPack.parse_status = (INT32)DaguCsDspErrBounds;
                    gPack.size = DAGU_CS35L41_DSP_PACK_MAX_BYTES;
                    DSP_LOG_WARN("cs35l41 dsp pack too large: %llu > %u\n",
                                 (unsigned long long)fileSize,
                                 (unsigned)DAGU_CS35L41_DSP_PACK_MAX_BYTES);
                    return DAGU_CS35L41_DSP_ERR_PARSE;
                }
                if (fileSize < (UINT64)want) want = (UINT32)fileSize;
            }
            if (outLen == 0u || outLen > (UINTN)want) {
                gPack.errno = 5; /* EIO: the read made no forward progress */
                gPack.size = total;
                DSP_LOG_WARN("cs35l41 dsp pack short read at offset=%llu want=%u got=%u\n",
                             (unsigned long long)offset, (unsigned)want,
                             (unsigned)outLen);
                return DAGU_CS35L41_DSP_ERR_IO;
            }
            total += (UINT32)outLen;
            offset += (UINT64)outLen;
            if (offset >= fileSize) break;
        }

        gPack.size = total;
        {
            const INT32 parsed = parsePack(total);
            if (parsed != DAGU_CS35L41_DSP_OK) {
                if (gPack.empty) {
                    DSP_LOG_INFO("cs35l41 dsp pack placeholder (flags=0); staying on ASPRX1\n");
                } else {
                    DSP_LOG_WARN("cs35l41 dsp pack rejected status=%d size=%u\n",
                                 (int)gPack.parse_status, (unsigned)total);
                }
            } else {
                DSP_LOG_INFO("cs35l41 dsp pack loaded size=%u flags=0x%x fw_id=0x%x fw_ver=0x%x\n",
                             (unsigned)total, (unsigned)gPack.flags, (unsigned)gPack.fw_id,
                             (unsigned)gPack.fw_ver);
            }
            return parsed;
        }
    }
#else
    gPack.parse_status = (INT32)DaguCsDspErrUnsupported;
    return DAGU_CS35L41_DSP_ERR_NO_LOADER;
#endif
}

/* ------------------------------------------------------------------------- */
/* Small hardware helpers                                                    */
/* ------------------------------------------------------------------------- */
struct EmitContext {
    const DaguCs35l41DspIo *io;
};

BOOL emitChunk(VOID *context, UINT32 reg, const UINT8 *data, UINT32 len)
{
    const EmitContext *emit = static_cast<const EmitContext *>(context);
    return emit->io->writeBlock(emit->io->ctx, reg, data, len) ? true : false;
}

BOOL ioWrite(const DaguCs35l41DspIo *io, UINT32 reg, UINT32 value)
{
    return io->write32(io->ctx, reg, value) ? true : false;
}

BOOL ioRead(const DaguCs35l41DspIo *io, UINT32 reg, UINT32 *value)
{
    return io->read32(io->ctx, reg, value) ? true : false;
}

BOOL ioOrMask(const DaguCs35l41DspIo *io, UINT32 reg, UINT32 mask)
{
    UINT32 value = 0u;
    if (!ioRead(io, reg, &value)) return false;
    return ioWrite(io, reg, value | mask);
}

VOID ioDelayUs(const DaguCs35l41DspIo *io, UINT32 us)
{
    if (io->delayUs) io->delayUs(io->ctx, us);
}

VOID ioSleepMs(const DaguCs35l41DspIo *io, UINT32 ms)
{
    if (io->sleepMs) io->sleepMs(io->ctx, ms);
}

/* Programs DSP1_RX1..RX8_SRC with the active stock-k81 mixer routing. */
BOOL programRxSources(const DaguCs35l41DspIo *io)
{
    UINT32 i;
    for (i = 0u; i < DAGU_CS35L41_DSP1_RX_SRC_COUNT; i++) {
        const UINT32 reg = DAGU_CS35L41_REG_DSP1_RX1_SRC + i * DAGU_CS35L41_DSP1_RX_SRC_STRIDE;
        if (!ioWrite(io, reg, kActiveRxSrc[i])) return false;
    }
    return true;
}

/* Applies the stock cs35l41_k81 Rev B2 errata patch (probe) and 6.144 MHz FS monitor
 * window (dai_set_sysclk) under one test-key unlock/lock pair. */
BOOL applyRevB2AndFsErrata(const DaguCs35l41DspIo *io)
{
    BOOL ok = true;
    if (!ioWrite(io, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_1)) return false;
    if (!ioWrite(io, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_2)) return false;

    ok = ioWrite(io, DAGU_CS35L41_REG_VIMON_SPKMON_RESYNC, 0u) && ok;
    ok = ioWrite(io, DAGU_CS35L41_REG_REVB2_ERRATA_4310, 0u) && ok;
    ok = ioWrite(io, DAGU_CS35L41_REG_VPVBST_FS_SEL, 0u) && ok;
    ok = ioWrite(io, DAGU_CS35L41_REG_BSTCVRT_DCM_CTRL, DAGU_CS35L41_BSTCVRT_DCM_CTRL_REVB2) && ok;
    ok = ioWrite(io, DAGU_CS35L41_REG_DSP1_YM_ACCEL_PL0_PRI, 0u) && ok;
    ok = ioWrite(io, DAGU_CS35L41_REG_DSP1_XM_ACCEL_PL0_PRI, 0u) && ok;
    ok = ioWrite(io, DAGU_CS35L41_REG_TST_FS_MON0, DAGU_CS35L41_TST_FS_MON0_6144K) && ok;

    ok = ioWrite(io, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_3) && ok;
    ok = ioWrite(io, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_4) && ok;
    return ok;
}

/* Applies the factory OTP trim map once per amplifier, matching cs35l41_otp_unpack()
 * in the stock cs35l41_k81 probe (after the Rev B2 errata, before the Halo load).
 * The OTP map is read from the chip, unpacked by the pure-C helper and applied with
 * read-modify-write under the test-key unlock. A chip whose (OTPID, DEVID_OTP) pair
 * is not in the stock map is latched as "unpacked" so coldLoad keeps going for
 * diagnostics instead of warning on every power-up. Returns FALSE only on I2C
 * failure (the lock key is still written back before returning). */
BOOL applyOtpUnpackOnce(UINT32 ampIndex, const DaguCs35l41DspIo *io)
{
    AmpState *amp = &gAmp[ampIndex];
    UINT32 raw3 = 0u, raw4 = 0u, otpId = 0u, devidOtp = 0u;
    UINT32 otpMem[DAGU_CS35L41_OTP_SIZE_WORDS];
    DaguCsDspRegUpdate updates[DAGU_CS35L41_OTP_MAX_UPDATES];
    BOOL matched = false;
    UINT32 count = 0u;
    UINT32 i;
    BOOL ok = true;

    if (amp->otp_unpacked) return true;

    if (!ioRead(io, DAGU_CS35L41_REG_IRQ1_RAW_STATUS4, &raw4)) return false;
    if (!ioRead(io, DAGU_CS35L41_REG_IRQ1_RAW_STATUS3, &raw3)) return false;
    if ((raw4 & DAGU_CS35L41_IRQ1_RAW4_OTP_BOOT_DONE) == 0u) {
        DSP_LOG_WARN("cs35l41[%u] OTP_BOOT_DONE not set raw3=0x%x raw4=0x%x; "
                     "attempting unpack anyway\n",
                     (unsigned)ampIndex, (unsigned)raw3, (unsigned)raw4);
    }
    if ((raw3 & DAGU_CS35L41_IRQ1_RAW3_OTP_BOOT_ERR) != 0u) {
        DSP_LOG_WARN("cs35l41[%u] OTP_BOOT_ERR raw3=0x%x raw4=0x%x; attempting unpack anyway\n",
                     (unsigned)ampIndex, (unsigned)raw3, (unsigned)raw4);
    }

    if (!ioRead(io, DAGU_CS35L41_REG_OTPID, &otpId)) return false;
    if (!ioRead(io, DAGU_CS35L41_REG_DEVID_OTP, &devidOtp)) return false;
    for (i = 0u; i < DAGU_CS35L41_OTP_SIZE_WORDS; i++) {
        if (!ioRead(io, DAGU_CS35L41_REG_OTP_MEM0 + i * 4u, &otpMem[i])) return false;
    }

    count = dagu_cs35l41_dsp_unpack_otp(otpId, devidOtp, otpMem, updates,
                                        DAGU_CS35L41_OTP_MAX_UPDATES, &matched);
    if (!matched) {
        DSP_LOG_WARN("cs35l41[%u] OTP map unmatched: id=0x%x devid_otp=0x%x raw3=0x%x "
                     "raw4=0x%x\n",
                     (unsigned)ampIndex, (unsigned)otpId, (unsigned)devidOtp,
                     (unsigned)raw3, (unsigned)raw4);
        amp->otp_unpacked = true;
        return true;
    }

    /* Unlock the test-key window (0x55, 0xAA). */
    if (!ioWrite(io, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_1)) return false;
    if (!ioWrite(io, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_2)) {
        ok = false;
    }
    for (i = 0u; ok && i < count; i++) {
        UINT32 cur = 0u;
        if (!ioRead(io, updates[i].reg, &cur) ||
            !ioWrite(io, updates[i].reg,
                     (cur & ~updates[i].mask) | (updates[i].value & updates[i].mask))) {
            ok = false;
        }
    }
    /* Always try to write the lock key back, even after a failed trim transfer. */
    if (!ioWrite(io, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_3)) ok = false;
    if (!ioWrite(io, DAGU_CS35L41_REG_TEST_KEY_CTL, DAGU_CS35L41_TEST_KEY_4)) ok = false;
    if (!ok) return false;

    amp->otp_unpacked = true;
    {
        UINT32 osc = 0u, ldoa = 0u;
        (void)ioRead(io, DAGU_CS35L41_REG_TRIM_OSC, &osc);
        (void)ioRead(io, DAGU_CS35L41_REG_PLL_LDOA, &ldoa);
        DSP_LOG_INFO("cs35l41[%u] OTP unpacked: id=0x%x devid=0x%x n=%u osc=0x%x ldoa=0x%x\n",
                     (unsigned)ampIndex, (unsigned)otpId, (unsigned)devidOtp,
                     (unsigned)count, (unsigned)osc, (unsigned)ldoa);
    }
    return true;
}

BOOL waitRegEquals(const DaguCs35l41DspIo *io, UINT32 reg, UINT32 expected, UINT32 totalUs,
                   UINT32 stepUs, UINT32 *lastValue)
{
    UINT32 elapsed = 0u;
    UINT32 value = 0u;
    for (;;) {
        if (!ioRead(io, reg, &value)) return false;
        if (lastValue != NULL) *lastValue = value;
        if (value == expected) return true;
        if (elapsed >= totalUs) return false;
        ioSleepMs(io, stepUs / 1000u);
        elapsed += stepUs;
    }
}

/* Sends one CSPL mailbox command and waits for the DSP ACK, mirroring
 * cs35l41_set_csplmboxcmd() in the stock Xiaomi k81 driver: clear both sticky
 * status bits, unmask the DSP mailbox IRQ, write the command, poll
 * IRQ1_STATUS2 bit 21 (or MBOX_2 == RUNNING for RESUME/REINIT) for up to
 * 20 ms, clear the AP sticky bit and re-mask the DSP mailbox IRQ. */
BOOL sendMailboxCmd(const DaguCs35l41DspIo *io, UINT32 cmd)
{
    UINT32 mask = 0u;
    UINT32 value = 0u;
    UINT32 i;
    BOOL acked = false;

    /* 1. Reset the DSP sticky bit. */
    if (!ioWrite(io, DAGU_CS35L41_REG_IRQ2_STATUS2, DAGU_CS35L41_DSP_VIRT1_MBOX_BIT)) {
        return false;
    }
    /* 2. Reset the AP sticky bit. */
    if (!ioWrite(io, DAGU_CS35L41_REG_IRQ1_STATUS2, DAGU_CS35L41_DSP_VIRT2_MBOX_BIT)) {
        return false;
    }
    /* 3. Unmask the DSP mailbox interrupt (IRQ2_MASK2 bit 20 = 0). */
    if (!ioRead(io, DAGU_CS35L41_REG_IRQ2_MASK2, &mask)) return false;
    if (!ioWrite(io, DAGU_CS35L41_REG_IRQ2_MASK2,
                 mask & ~DAGU_CS35L41_DSP_VIRT1_MBOX_BIT)) {
        return false;
    }
    /* 4. Post the mailbox command. */
    if (!ioWrite(io, DAGU_CS35L41_REG_DSP_VIRT1_MBOX_1, cmd)) return false;

    /* 5. Poll for the DSP ACK: IRQ1_STATUS2 bit 21, or DSP_MBOX_2 == 0 when the
     *    command is RESUME/REINIT (the core reports RUNNING when it has acked). */
    for (i = 0u; i < 10u; i++) {
        if (ioRead(io, DAGU_CS35L41_REG_IRQ1_STATUS2, &value) &&
            (value & DAGU_CS35L41_DSP_VIRT2_MBOX_BIT) != 0u) {
            acked = true;
            break;
        }
        if (cmd == DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_RESUME ||
            cmd == DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_REINIT) {
            if (ioRead(io, DAGU_CS35L41_REG_DSP_MBOX_2, &value) && value == 0u) {
                acked = true;
                break;
            }
        }
        if (i + 1u < 10u) ioSleepMs(io, 2u);
    }

    /* Clear the AP sticky bit when it was set (written 1 to clear). */
    if (acked && ioRead(io, DAGU_CS35L41_REG_IRQ1_STATUS2, &value) &&
        (value & DAGU_CS35L41_DSP_VIRT2_MBOX_BIT) != 0u) {
        (void)ioWrite(io, DAGU_CS35L41_REG_IRQ1_STATUS2,
                      DAGU_CS35L41_DSP_VIRT2_MBOX_BIT);
    }

    /* Re-mask the DSP mailbox interrupt; best effort on the teardown path. */
    if (ioRead(io, DAGU_CS35L41_REG_IRQ2_MASK2, &mask)) {
        (void)ioWrite(io, DAGU_CS35L41_REG_IRQ2_MASK2,
                      mask | DAGU_CS35L41_DSP_VIRT1_MBOX_BIT);
    }
    return acked;
}

/* DSP_MBOX_2 handshake after the core starts: RESUME for a paused/running core, REINIT
 * for one that asked for it, then wait for the core to acknowledge (mailbox 0). */
BOOL mailboxHandshake(const DaguCs35l41DspIo *io)
{
    UINT32 mailbox = 0u;

    if (!ioRead(io, DAGU_CS35L41_REG_DSP_MBOX_2, &mailbox)) return false;
    if (mailbox == DAGU_CS35L41_DSP_MBOX_2_PAUSED ||
        mailbox == DAGU_CS35L41_DSP_MBOX_2_RUNNING) {
        return sendMailboxCmd(io, DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_RESUME);
    } else if (mailbox == DAGU_CS35L41_DSP_MBOX_2_RDY_FOR_REINIT) {
        return sendMailboxCmd(io, DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_REINIT);
    }
    return false;
}

/* Reads CAL_R_SELECTED / CAL_SET_STATUS into telemetry. A read failure or a not-yet-settled
 * status is NOT a load failure: the first audio frames are what make the DSP update it. */
VOID readCalTelemetry(UINT32 ampIndex, const DaguCs35l41DspIo *io)
{
    AmpState *amp = &gAmp[ampIndex];
    const DaguCsDspWmfwInfo *wmfw = &gPack.wmfw;
    UINT32 value = 0u;

    if (wmfw->cspl_present == false) return;
    if (wmfw->cal_r_selected_addr != 0u &&
        ioRead(io, wmfw->cal_r_selected_addr, &value)) {
        amp->cal_r_selected = value;
    }
    if (wmfw->cal_set_status_addr != 0u &&
        ioRead(io, wmfw->cal_set_status_addr, &value)) {
        amp->cal_set_status = value;
    }
}

/* Stops the Halo core, forces the verified ASPRX1 bypass and marks the amp FAILED. Logs
 * exactly one warning; the caller's normal power-up continues in bypass. */
INT32 ironFallback(UINT32 ampIndex, const DaguCs35l41DspIo *io, INT32 error, UINT32 stage)
{
    AmpState *amp = &gAmp[ampIndex];

    (void)stage;
    (void)ioWrite(io, DAGU_CS35L41_REG_HALO_CCM_CORE_CTRL, 0u);
    (void)ioWrite(io, DAGU_CS35L41_REG_HALO_CORE_SOFT_RESET,
                  DAGU_CS35L41_HALO_CORE_SOFT_RESET_EN);
    (void)ioWrite(io, DAGU_CS35L41_REG_DSP_CLK_CTRL, 0u);
    (void)ioWrite(io, DAGU_CS35L41_REG_DAC_PCM1_SRC, DAGU_CS35L41_DSP_DAC_PCM1_SRC_ASPRX1);

    amp->last_rc = error;
    amp->dac_src = DAGU_CS35L41_DSP_DAC_PCM1_SRC_ASPRX1;
    /* Keep the last HALO_STATE captured by a timeout diagnostic; other failures
     * still report the stopped core as 0. */
    if (error != DAGU_CS35L41_DSP_ERR_TIMEOUT) amp->halo_state = 0u;
    amp->fallbacks++;
    __atomic_store_n(&amp->state, (UINT32)DaguCsDspAmpFailed, __ATOMIC_RELEASE);
    DSP_LOG_WARN("cs35l41[%u] DSP stage %u failed rc=%d; core stopped, DAC_PCM1_SRC=0x08 "
                 "ASPRX1 bypass\n",
                 (unsigned)ampIndex, (unsigned)stage, (int)error);
    return error;
}

/* ------------------------------------------------------------------------- */
/* Cold load / warm resume                                                   */
/* ------------------------------------------------------------------------- */
INT32 coldLoad(UINT32 ampIndex, const DaguCs35l41DspIo *io)
{
    const DaguCsDspCsfwHeader *hdr = &gPack.hdr;
    const DaguCsDspWmfwInfo *wmfw = &gPack.wmfw;
    AmpState *amp = &gAmp[ampIndex];
    EmitContext emit;
    DaguCsDspStatus st;
    DaguCsDspRegWrite mpu[DAGU_CS35L41_MPU_WRITE_COUNT];
    UINT32 chunks = 0u;
    UINT32 count = 0u;
    UINT32 i;
    UINT32 lastHalo = 0u;

    emit.io = io;

    /* 1. DSP clock on. */
    if (!ioWrite(io, DAGU_CS35L41_REG_DSP_CLK_CTRL, DAGU_CS35L41_DSP_CLK_CTRL_ENABLE)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }

    /* 2. Stop the core cleanly: stock cs35l41_k81 cold boot only clears CCM_CORE_CTRL
     *    and the watchdog; HALO_CORE_SOFT_RESET is reserved for wm_halo_stop_core(). */
    if (!ioWrite(io, DAGU_CS35L41_REG_HALO_CCM_CORE_CTRL, 0u)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }
    if (!ioWrite(io, DAGU_CS35L41_REG_HALO_WDT_CONTROL, 0u)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }

    /* 2b. Rev B2 errata (XM/YM accel priority, resync, DCM) + 6.144 MHz FS monitor window,
     *     then the factory OTP trim unpack: the stock cs35l41_k81 probe order. */
    if (!applyRevB2AndFsErrata(io)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }
    if (!applyOtpUnpackOnce(ampIndex, io)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }

    /* 3. WMFW firmware regions. */
    st = dagu_cs35l41_dsp_emit_wmfw_chunks(gPackBuf + hdr->wmfw_off, hdr->wmfw_len, emitChunk,
                                           &emit, &chunks);
    if (st != DaguCsDspOk) return DAGU_CS35L41_DSP_ERR_HW;

    /* 4. This amplifier's WMDR tuning bin. */
    st = dagu_cs35l41_dsp_emit_chunks(gPackBuf + hdr->bin_off[ampIndex],
                                      hdr->bin_len[ampIndex], wmfw, emitChunk, &emit, &chunks);
    if (st != DaguCsDspOk) return DAGU_CS35L41_DSP_ERR_HW;

    /* 5. Calibration controls (only when the pack carries a valid record for this amp). */
    if (hdr->cal_valid[ampIndex]) {
        if (wmfw->cspl_present == false) return DAGU_CS35L41_DSP_ERR_PARSE;
        if (!ioWrite(io, wmfw->cal_ambient_addr, hdr->cal_ambient[ampIndex])) {
            return DAGU_CS35L41_DSP_ERR_HW;
        }
        if (!ioWrite(io, wmfw->cal_r_addr, hdr->cal_r[ampIndex])) {
            return DAGU_CS35L41_DSP_ERR_HW;
        }
        if (!ioWrite(io, wmfw->cal_status_addr, hdr->cal_status[ampIndex])) {
            return DAGU_CS35L41_DSP_ERR_HW;
        }
        if (!ioWrite(io, wmfw->cal_checksum_addr,
                     dagu_cs35l41_dsp_cal_checksum(hdr->cal_r[ampIndex],
                                                   hdr->cal_status[ampIndex]))) {
            return DAGU_CS35L41_DSP_ERR_HW;
        }
    }

    /* 6. MPU allow table: unlock, 4 banks x 5 allow registers, lock. */
    count = dagu_cs35l41_dsp_mpu_writes(mpu, DAGU_CS35L41_MPU_WRITE_COUNT);
    for (i = 0u; i < count; i++) {
        if (!ioWrite(io, mpu[i].reg, mpu[i].value)) return DAGU_CS35L41_DSP_ERR_HW;
    }

    /* 7. Sample-rate blocks (48 kHz) for all eight RX and TX paths. */
    for (i = 0u; i < DAGU_CS35L41_DSP1_RATE_COUNT; i++) {
        if (!ioWrite(io, DAGU_CS35L41_REG_DSP1_RX1_RATE + i * DAGU_CS35L41_DSP1_RATE_STRIDE,
                     DAGU_CS35L41_DSP_RATE_48KHZ)) {
            return DAGU_CS35L41_DSP_ERR_HW;
        }
        if (!ioWrite(io, DAGU_CS35L41_REG_DSP1_TX1_RATE + i * DAGU_CS35L41_DSP1_RATE_STRIDE,
                     DAGU_CS35L41_DSP_RATE_48KHZ)) {
            return DAGU_CS35L41_DSP_ERR_HW;
        }
    }
    ioDelayUs(io, 300u);

    /* 8. Active mixer routing and monitors. */
    if (!programRxSources(io)) return DAGU_CS35L41_DSP_ERR_HW;
    if (!ioOrMask(io, DAGU_CS35L41_REG_PWR_CTRL2, DAGU_CS35L41_PWR_CTRL2_MONITOR_MASK)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }
    if (!ioOrMask(io, DAGU_CS35L41_REG_PWR_CTRL3,
                  DAGU_CS35L41_PWR_CTRL3_CLASSH_EN | DAGU_CS35L41_PWR_CTRL3_DRE_EN)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }
    if (!ioOrMask(io, DAGU_CS35L41_REG_BSTCVRT_VCTRL2,
                  DAGU_CS35L41_BSTCVRT_VCTRL2_CLASSH_TRACKING)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }
    /* Stock DAPM enables ASPRX1 before DSP1 starts; AMP_EN/GLOBAL_EN are still 0 here. */
    if (!ioOrMask(io, DAGU_CS35L41_REG_SP_ENABLES, DAGU_CS35L41_SP_ENABLES_ASP_RX1_EN)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }

    /* 9. Start the Halo core: set ONLY HALO_CORE_EN (wm_halo_start_core()).
     *    Never pulse HALO_CORE_RESET while DSP_CLK_CTRL == 3 and CORE_EN == 1. */
    UINT32 haloPre = 0xFFFFFFFFu, xm0 = 0u, pm0 = 0u;
    if (wmfw->halo_state_addr != 0u) (void)ioRead(io, wmfw->halo_state_addr, &haloPre);
    (void)ioRead(io, DAGU_CS35L41_DSP_XM_UNPACKED24_BASE, &xm0);
    (void)ioRead(io, DAGU_CS35L41_DSP_PM_PACKED_BASE, &pm0);

    if (!ioWrite(io, DAGU_CS35L41_REG_HALO_CCM_CORE_CTRL, DAGU_CS35L41_HALO_CORE_EN)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }

    /* 10. Wait for Halo state RUN (2): 2 ms steps, 100 ms bound. */
    if (wmfw->halo_state_addr == 0u) return DAGU_CS35L41_DSP_ERR_PARSE;
    if (!waitRegEquals(io, wmfw->halo_state_addr, 2u, 100000u, 2000u, &lastHalo)) {
        UINT32 ccm = 0u, clk = 0u, gclk = 0u, pll = 0u, mbox2 = 0u;
        UINT32 raw1 = 0u, raw2 = 0u, raw3 = 0u, raw4 = 0u;
        UINT32 scr1 = 0u, scr2 = 0u, scr3 = 0u, scr4 = 0u;
        UINT32 hb1 = 0u, hb2 = 0u, fwst = 0u, csplSt = 0u, csplErr = 0u;
        UINT32 xmVio = 0u, ymVio = 0u, pmVio = 0u, ahbDbg = 0u;
        UINT32 fsHw = 0u, blkSize = 0u, spEn = 0u, softReset = 0u;
        UINT32 trimOsc = 0u, pllLdoa = 0u;
        (void)ioRead(io, DAGU_CS35L41_REG_HALO_CCM_CORE_CTRL, &ccm);
        (void)ioRead(io, DAGU_CS35L41_REG_DSP_CLK_CTRL, &clk);
        (void)ioRead(io, DAGU_CS35L41_REG_GLOBAL_CLK_CTRL, &gclk);
        (void)ioRead(io, DAGU_CS35L41_REG_PLL_CLK_CTRL, &pll);
        (void)ioRead(io, DAGU_CS35L41_REG_DSP_MBOX_2, &mbox2);
        (void)ioRead(io, DAGU_CS35L41_REG_IRQ1_RAW_STATUS1, &raw1);
        (void)ioRead(io, DAGU_CS35L41_REG_IRQ1_RAW_STATUS2, &raw2);
        (void)ioRead(io, DAGU_CS35L41_REG_IRQ1_RAW_STATUS3, &raw3);
        (void)ioRead(io, DAGU_CS35L41_REG_IRQ1_RAW_STATUS4, &raw4);
        (void)ioRead(io, DAGU_CS35L41_REG_HALO_SCRATCH1, &scr1);
        (void)ioRead(io, DAGU_CS35L41_REG_HALO_SCRATCH2, &scr2);
        (void)ioRead(io, DAGU_CS35L41_REG_HALO_SCRATCH3, &scr3);
        (void)ioRead(io, DAGU_CS35L41_REG_HALO_SCRATCH4, &scr4);
        (void)ioRead(io, wmfw->halo_state_addr + 4u, &hb1);
        ioSleepMs(io, 20u);
        (void)ioRead(io, wmfw->halo_state_addr + 4u, &hb2);
        (void)ioRead(io, wmfw->halo_state_addr + 9u * 4u, &fwst);
        (void)ioRead(io, wmfw->halo_state_addr + 7u * 4u, &fsHw);
        (void)ioRead(io, wmfw->halo_state_addr + 2u * 4u, &blkSize);
        (void)ioRead(io, DAGU_CS35L41_REG_SP_ENABLES, &spEn);
        (void)ioRead(io, DAGU_CS35L41_REG_HALO_CORE_SOFT_RESET, &softReset);
        (void)ioRead(io, DAGU_CS35L41_REG_TRIM_OSC, &trimOsc);
        (void)ioRead(io, DAGU_CS35L41_REG_PLL_LDOA, &pllLdoa);
        if (wmfw->cspl_present) {
            const UINT32 csplBase = DAGU_CS35L41_DSP_XM_UNPACKED24_BASE + wmfw->cspl_xm_base * 4u;
            (void)ioRead(io, csplBase + 2u * 4u, &csplSt);
            (void)ioRead(io, csplBase + 3u * 4u, &csplErr);
        }
        (void)ioRead(io, DAGU_CS35L41_REG_HALO_MPU_XM_VIO_STATUS, &xmVio);
        (void)ioRead(io, DAGU_CS35L41_REG_HALO_MPU_YM_VIO_STATUS, &ymVio);
        (void)ioRead(io, DAGU_CS35L41_REG_HALO_MPU_PM_VIO_STATUS, &pmVio);
        (void)ioRead(io, DAGU_CS35L41_REG_HALO_AHBM_WINDOW_DEBUG_1, &ahbDbg);
        amp->halo_state = lastHalo;
        DSP_LOG_WARN("cs35l41[%u] HALO_STATE timeout: pre=0x%x halo=0x%x hb=0x%x->0x%x "
                     "fwst=0x%x cspl=(st=0x%x err=0x%x) ccm=0x%x clk=0x%x gclk=0x%x pll=0x%x\n",
                     (unsigned)ampIndex, (unsigned)haloPre, (unsigned)lastHalo, (unsigned)hb1,
                     (unsigned)hb2, (unsigned)fwst, (unsigned)csplSt, (unsigned)csplErr,
                     (unsigned)ccm, (unsigned)clk, (unsigned)gclk, (unsigned)pll);
        DSP_LOG_WARN("cs35l41[%u] HALO_STATE diag2: mbox2=0x%x raw=(0x%x,0x%x,0x%x,0x%x) "
                     "fs=%u blk=0x%x sp=0x%x srst=0x%x osc=0x%x ldoa=0x%x xm0=0x%x pm0=0x%x "
                     "scr=(0x%x,0x%x,0x%x,0x%x) vio=(0x%x,0x%x,0x%x) ahb=0x%x\n",
                     (unsigned)ampIndex, (unsigned)mbox2, (unsigned)raw1, (unsigned)raw2,
                     (unsigned)raw3, (unsigned)raw4, (unsigned)fsHw, (unsigned)blkSize,
                     (unsigned)spEn, (unsigned)softReset, (unsigned)trimOsc,
                     (unsigned)pllLdoa, (unsigned)xm0, (unsigned)pm0, (unsigned)scr1,
                     (unsigned)scr2, (unsigned)scr3, (unsigned)scr4, (unsigned)xmVio,
                     (unsigned)ymVio, (unsigned)pmVio, (unsigned)ahbDbg);
        return DAGU_CS35L41_DSP_ERR_TIMEOUT;
    }

    /* 11. Mailbox handshake. */
    if (!mailboxHandshake(io)) return DAGU_CS35L41_DSP_ERR_HW;

    /* 12. Route DSP1TX1 into DAC PCM1. */
    if (!ioWrite(io, DAGU_CS35L41_REG_DAC_PCM1_SRC, DAGU_CS35L41_DSP_DAC_PCM1_SRC_DSP1TX1)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }

    /* 13. Telemetry read-back (never fatal). */
    readCalTelemetry(ampIndex, io);
    {
        UINT32 hb = 0u;
        UINT32 fsHw = 0u, raw3 = 0u;
        (void)ioRead(io, wmfw->halo_state_addr + 4u, &hb);
        (void)ioRead(io, wmfw->halo_state_addr + 7u * 4u, &fsHw);
        (void)ioRead(io, DAGU_CS35L41_REG_IRQ1_RAW_STATUS3, &raw3);
        DSP_LOG_INFO("cs35l41[%u] Halo DSP running: halo=0x2 hb=0x%x fs=%u raw3=0x%x "
                     "cal_r=%u sel=%u set=%u\n",
                     (unsigned)ampIndex, (unsigned)hb, (unsigned)fsHw, (unsigned)raw3,
                     (unsigned)hdr->cal_r[ampIndex], (unsigned)amp->cal_r_selected,
                     (unsigned)amp->cal_set_status);
    }

    /* 14. RUNNING. */
    amp->cal_valid = hdr->cal_valid[ampIndex];
    amp->cal_r = hdr->cal_r[ampIndex];
    amp->halo_state = 2u;
    amp->dac_src = DAGU_CS35L41_DSP_DAC_PCM1_SRC_DSP1TX1;
    amp->last_rc = DAGU_CS35L41_DSP_OK;
    amp->loads++;
    __atomic_store_n(&amp->state, (UINT32)DaguCsDspAmpRunning, __ATOMIC_RELEASE);
    return DAGU_CS35L41_DSP_OK;
}

/* Returns OK on a successful warm resume, DAGU_CS35L41_DSP_ERR_STATE when HALO_STATE is
 * not RUN (caller then cold loads), or another negative error (caller falls back). */
INT32 warmResume(UINT32 ampIndex, const DaguCs35l41DspIo *io)
{
    const DaguCsDspWmfwInfo *wmfw = &gPack.wmfw;
    AmpState *amp = &gAmp[ampIndex];
    UINT32 halo = 0u;

    if (wmfw->halo_state_addr == 0u) return DAGU_CS35L41_DSP_ERR_STATE;
    if (!ioRead(io, wmfw->halo_state_addr, &halo)) return DAGU_CS35L41_DSP_ERR_STATE;
    if (halo != 2u) return DAGU_CS35L41_DSP_ERR_STATE;

    if (!programRxSources(io)) return DAGU_CS35L41_DSP_ERR_HW;
    if (!ioOrMask(io, DAGU_CS35L41_REG_PWR_CTRL2, DAGU_CS35L41_PWR_CTRL2_MONITOR_MASK)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }
    if (!sendMailboxCmd(io, DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_RESUME)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }
    if (!ioWrite(io, DAGU_CS35L41_REG_DAC_PCM1_SRC, DAGU_CS35L41_DSP_DAC_PCM1_SRC_DSP1TX1)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }

    readCalTelemetry(ampIndex, io);
    amp->cal_valid = gPack.hdr.cal_valid[ampIndex];
    amp->cal_r = gPack.hdr.cal_r[ampIndex];
    amp->halo_state = 2u;
    amp->dac_src = DAGU_CS35L41_DSP_DAC_PCM1_SRC_DSP1TX1;
    amp->last_rc = DAGU_CS35L41_DSP_OK;
    amp->resumes++;
    __atomic_store_n(&amp->state, (UINT32)DaguCsDspAmpRunning, __ATOMIC_RELEASE);
    return DAGU_CS35L41_DSP_OK;
}

/* Re-arms an amp that is already RUNNING (a second power-up without a power-down). */
INT32 rearmRunning(UINT32 ampIndex, const DaguCs35l41DspIo *io)
{
    const DaguCsDspWmfwInfo *wmfw = &gPack.wmfw;
    AmpState *amp = &gAmp[ampIndex];
    UINT32 halo = 0u;

    if (wmfw->halo_state_addr == 0u) return DAGU_CS35L41_DSP_ERR_STATE;
    if (!ioRead(io, wmfw->halo_state_addr, &halo)) return DAGU_CS35L41_DSP_ERR_STATE;
    if (halo != 2u) return DAGU_CS35L41_DSP_ERR_STATE;

    if (!programRxSources(io)) return DAGU_CS35L41_DSP_ERR_HW;
    if (!ioOrMask(io, DAGU_CS35L41_REG_PWR_CTRL2, DAGU_CS35L41_PWR_CTRL2_MONITOR_MASK)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }
    if (!ioWrite(io, DAGU_CS35L41_REG_DAC_PCM1_SRC, DAGU_CS35L41_DSP_DAC_PCM1_SRC_DSP1TX1)) {
        return DAGU_CS35L41_DSP_ERR_HW;
    }
    readCalTelemetry(ampIndex, io);
    amp->halo_state = 2u;
    amp->dac_src = DAGU_CS35L41_DSP_DAC_PCM1_SRC_DSP1TX1;
    amp->last_rc = DAGU_CS35L41_DSP_OK;
    return DAGU_CS35L41_DSP_OK;
}

BOOL ioValid(const DaguCs35l41DspIo *io)
{
    return (io != NULL && io->read32 != NULL && io->write32 != NULL &&
            io->writeBlock != NULL && io->delayUs != NULL && io->sleepMs != NULL)
               ? true
               : false;
}

}  // namespace

extern "C" UINT32 dagu_cs35l41_dsp_get_policy_mask(VOID)
{
    policyInitOnce();
    return __atomic_load_n(&gPolicyMask, __ATOMIC_ACQUIRE);
}

extern "C" VOID dagu_cs35l41_dsp_set_policy_mask(UINT32 mask)
{
    policyInitOnce();
    __atomic_store_n(&gPolicyMask, mask & DAGU_CS35L41_DSP_POLICY_MASK, __ATOMIC_RELEASE);
}

extern "C" VOID dagu_cs35l41_dsp_get_status(DaguCs35l41DspStatus *out)
{
    UINT32 i;

    if (out == NULL) return;
    policyInitOnce();

    out->pack_attempted = gPack.attempted;
    out->pack_loaded = gPack.loaded;
    out->pack_empty = gPack.empty;
    out->pack_size = gPack.size;
    out->pack_flags = gPack.flags;
    out->pack_errno = gPack.errno;
    out->pack_status = gPack.parse_status;
    out->fw_id = gPack.fw_id;
    out->fw_ver = gPack.fw_ver;
    out->policy_mask = __atomic_load_n(&gPolicyMask, __ATOMIC_ACQUIRE);

    for (i = 0u; i < DAGU_CS35L41_DSP_AMP_COUNT; i++) {
        const AmpState *amp = &gAmp[i];
        DaguCs35l41DspAmpStatus *dst = &out->amp[i];
        const UINT32 state = __atomic_load_n(&amp->state, __ATOMIC_ACQUIRE);
        dst->state = (DaguCs35l41DspAmpState)state;
        dst->cal_valid = amp->cal_valid;
        dst->cal_r = amp->cal_r;
        dst->halo_state = amp->halo_state;
        dst->cal_set_status = amp->cal_set_status;
        dst->cal_r_selected = amp->cal_r_selected;
        dst->dac_src = amp->dac_src;
        dst->last_rc = amp->last_rc;
        dst->loads = amp->loads;
        dst->resumes = amp->resumes;
        dst->fallbacks = amp->fallbacks;
    }
}

extern "C" INT32 dagu_cs35l41_dsp_ensure_running(UINT32 amp_index, const DaguCs35l41DspIo *io)
{
    AmpState *amp;
    INT32 rc;
    UINT32 state;

    if (amp_index >= DAGU_CS35L41_DSP_AMP_COUNT || !ioValid(io)) {
        return DAGU_CS35L41_DSP_ERR_ARGS;
    }
    amp = &gAmp[amp_index];

    rc = loadPackOnce();
    if (rc != DAGU_CS35L41_DSP_OK) {
        /* Missing/empty/invalid pack: stay on the verified ASPRX1 bypass, no hardware
         * writes at all (the caller's TDM init already selected ASPRX1). */
        amp->last_rc = rc;
        amp->dac_src = DAGU_CS35L41_DSP_DAC_PCM1_SRC_ASPRX1;
        amp->halo_state = 0u;
        __atomic_store_n(&amp->state, (UINT32)DaguCsDspAmpFailed, __ATOMIC_RELEASE);
        return rc;
    }

    state = __atomic_load_n(&amp->state, __ATOMIC_ACQUIRE);
    if (state == (UINT32)DaguCsDspAmpPaused) {
        rc = warmResume(amp_index, io);
        if (rc == DAGU_CS35L41_DSP_OK) return rc;
        if (rc != DAGU_CS35L41_DSP_ERR_STATE) {
            return ironFallback(amp_index, io, rc, 1u);
        }
        /* HALO_STATE != RUN: fall through to a full cold load. */
    } else if (state == (UINT32)DaguCsDspAmpRunning) {
        rc = rearmRunning(amp_index, io);
        if (rc == DAGU_CS35L41_DSP_OK) return rc;
        if (rc != DAGU_CS35L41_DSP_ERR_STATE) {
            return ironFallback(amp_index, io, rc, 2u);
        }
        /* Core was not actually running: cold load. */
    }

    rc = coldLoad(amp_index, io);
    if (rc != DAGU_CS35L41_DSP_OK) {
        return ironFallback(amp_index, io, rc, 0u);
    }
    return DAGU_CS35L41_DSP_OK;
}

extern "C" VOID dagu_cs35l41_dsp_pause_if_running(UINT32 amp_index,
                                                   const DaguCs35l41DspIo *io)
{
    AmpState *amp;
    UINT32 state;

    if (amp_index >= DAGU_CS35L41_DSP_AMP_COUNT || io == NULL || io->write32 == NULL) return;
    amp = &gAmp[amp_index];
    state = __atomic_load_n(&amp->state, __ATOMIC_ACQUIRE);
    if (state != (UINT32)DaguCsDspAmpRunning) return;

    /* Keep the loaded firmware across playback sessions: pause, do not unload. The
     * pause command is best-effort and bounded to the sendMailboxCmd poll window. */
    if (io->read32 != NULL &&
        sendMailboxCmd(io, DAGU_CS35L41_DSP_VIRT1_MBOX_CMD_PAUSE)) {
        amp->last_rc = DAGU_CS35L41_DSP_OK;
        DSP_LOG_DEBUG("cs35l41[%u] DSP paused\n", (unsigned)amp_index);
    } else {
        amp->last_rc = DAGU_CS35L41_DSP_ERR_HW;
        DSP_LOG_DEBUG("cs35l41[%u] DSP PAUSE write failed; next power-up re-checks HALO_STATE\n",
                      (unsigned)amp_index);
    }
    __atomic_store_n(&amp->state, (UINT32)DaguCsDspAmpPaused, __ATOMIC_RELEASE);
}

extern "C" INT32 dagu_cs35l41_dsp_stop_amp(UINT32 amp_index, const DaguCs35l41DspIo *io)
{
    AmpState *amp;
    BOOL ok = true;

    if (amp_index >= DAGU_CS35L41_DSP_AMP_COUNT || !ioValid(io)) {
        return DAGU_CS35L41_DSP_ERR_ARGS;
    }
    amp = &gAmp[amp_index];

    /* Stop the Halo core and force the verified ASPRX1 bypass. Every write is attempted so
     * a single failed transfer cannot leave the DAC routed to a dead DSP. */
    ok = ioWrite(io, DAGU_CS35L41_REG_HALO_CCM_CORE_CTRL, 0u) && ok;
    ok = ioWrite(io, DAGU_CS35L41_REG_HALO_CORE_SOFT_RESET,
                 DAGU_CS35L41_HALO_CORE_SOFT_RESET_EN) &&
         ok;
    ok = ioWrite(io, DAGU_CS35L41_REG_DSP_CLK_CTRL, 0u) && ok;
    ok = ioWrite(io, DAGU_CS35L41_REG_DAC_PCM1_SRC,
                 DAGU_CS35L41_DSP_DAC_PCM1_SRC_ASPRX1) &&
         ok;

    amp->state = (UINT32)DaguCsDspAmpUnloaded;
    amp->dac_src = DAGU_CS35L41_DSP_DAC_PCM1_SRC_ASPRX1;
    amp->halo_state = 0u;
    amp->otp_unpacked = false;
    amp->last_rc = ok ? DAGU_CS35L41_DSP_OK : DAGU_CS35L41_DSP_ERR_HW;
    return ok ? DAGU_CS35L41_DSP_OK : DAGU_CS35L41_DSP_ERR_HW;
}

extern "C" INT32 dagu_cs35l41_dsp_reload_amp(UINT32 amp_index, const DaguCs35l41DspIo *io)
{
    AmpState *amp;
    UINT32 pwr1 = 0u;

    if (amp_index >= DAGU_CS35L41_DSP_AMP_COUNT || !ioValid(io)) {
        return DAGU_CS35L41_DSP_ERR_ARGS;
    }
    amp = &gAmp[amp_index];

    /* Mark UNLOADED first: even when the bus is unavailable, the next power-up cold loads. */
    __atomic_store_n(&amp->state, (UINT32)DaguCsDspAmpUnloaded, __ATOMIC_RELEASE);
    amp->last_rc = DAGU_CS35L41_DSP_OK;

    if (!ioRead(io, DAGU_CS35L41_REG_PWR_CTRL1, &pwr1)) {
        amp->last_rc = DAGU_CS35L41_DSP_ERR_HW;
        return DAGU_CS35L41_DSP_ERR_HW;
    }
    if ((pwr1 & DAGU_CS35L41_PWR_CTRL1_GLOBAL_EN) == 0u) {
        /* Powered down: leave UNLOADED, the next power-up cold loads. */
        return DAGU_CS35L41_DSP_OK;
    }
    return dagu_cs35l41_dsp_ensure_running(amp_index, io);
}

extern "C" INT32 dagu_cs35l41_dsp_refresh_amp(UINT32 amp_index, const DaguCs35l41DspIo *io)
{
    AmpState *amp;
    BOOL ok = true;
    UINT32 value = 0u;

    if (amp_index >= DAGU_CS35L41_DSP_AMP_COUNT || !ioValid(io)) {
        return DAGU_CS35L41_DSP_ERR_ARGS;
    }
    amp = &gAmp[amp_index];

    if (ioRead(io, DAGU_CS35L41_REG_DAC_PCM1_SRC, &value)) {
        amp->dac_src = value & DAGU_CS35L41_DSP_DAC_PCM1_SRC_MASK;
    } else {
        ok = false;
    }
    if (gPack.loaded) {
        const DaguCsDspWmfwInfo *wmfw = &gPack.wmfw;
        if (wmfw->halo_state_addr != 0u) {
            if (ioRead(io, wmfw->halo_state_addr, &value)) {
                amp->halo_state = value;
            } else {
                ok = false;
            }
        }
        if (wmfw->cspl_present) {
            if (wmfw->cal_r_selected_addr != 0u &&
                ioRead(io, wmfw->cal_r_selected_addr, &value)) {
                amp->cal_r_selected = value;
            }
            if (wmfw->cal_set_status_addr != 0u &&
                ioRead(io, wmfw->cal_set_status_addr, &value)) {
                amp->cal_set_status = value;
            }
        }
    }
    return ok ? DAGU_CS35L41_DSP_OK : DAGU_CS35L41_DSP_ERR_HW;
}

extern "C" INT32 dagu_cs35l41_dsp_cmd_reload(UINT32 mask)
{
    UINT32 selected = mask & DAGU_CS35L41_DSP_POLICY_MASK;
    UINT32 i;

    if (selected == 0u) selected = DAGU_CS35L41_DSP_POLICY_ALL;

    for (i = 0u; i < DAGU_CS35L41_DSP_AMP_COUNT; i++) {
        if ((selected & BIT(i)) == 0u) continue;
        gAmp[i].last_rc = DAGU_CS35L41_DSP_OK;
        __atomic_store_n(&gAmp[i].state, (UINT32)DaguCsDspAmpUnloaded, __ATOMIC_RELEASE);
    }

    /* If the earlier lazy load failed (for example the file was installed later), allow the
     * next load to re-read the pack. A good pack is kept so other running amps are safe. */
    if (!gPack.loaded) gPack.attempted = false;

#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)
    return dagu_audio_amp_dsp_reload(selected);
#else
    return DAGU_CS35L41_DSP_ERR_NO_LOADER;
#endif
}

extern "C" INT32 dagu_cs35l41_dsp_cmd_reset(UINT32 mask)
{
    UINT32 selected = mask & DAGU_CS35L41_DSP_POLICY_MASK;

    if (selected == 0u) selected = DAGU_CS35L41_DSP_POLICY_ALL;

#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)
    return dagu_audio_amp_dsp_reset(selected);
#else
    for (UINT32 i = 0u; i < DAGU_CS35L41_DSP_AMP_COUNT; i++) {
        if ((selected & BIT(i)) == 0u) continue;
        gAmp[i].state = (UINT32)DaguCsDspAmpUnloaded;
        gAmp[i].dac_src = DAGU_CS35L41_DSP_DAC_PCM1_SRC_ASPRX1;
        gAmp[i].halo_state = 0u;
        gAmp[i].otp_unpacked = false;
    }
    return DAGU_CS35L41_DSP_ERR_NO_LOADER;
#endif
}

extern "C" INT32 dagu_cs35l41_dsp_load_image(const UINT8 *data, UINT32 len)
{
    UINT32 i;

    if (data == NULL || len == 0u || len > DAGU_CS35L41_DSP_PACK_MAX_BYTES) {
        return DAGU_CS35L41_DSP_ERR_ARGS;
    }
    for (i = 0u; i < len; i++) gPackBuf[i] = data[i];

    packResetFields();
    gPack.attempted = true;
    return parsePack(len);
}

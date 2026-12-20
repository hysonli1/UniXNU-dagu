/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Phase E/F on dagu (Xiaomi Pad 6, SM8250-AC): the WCD938x analog microphone path
 * (`swr2 @ 0x03230000` -> Bolero TX macro DEC0/DEC1), the native 2ch HAL capture and the
 * single-microphone `audio.mic` diagnostic.
 * DaguAudioMic.h is the map (signal chain, register table, why there is no PMIC
 * DMIC_EN/DMIC_SEL here); this file is the code.
 *
 * Setup, in the fixed order the ADSP requires (J716fAdspProbe.cpp:1882-2030 minus its PM8150B
 * SPMI writes, which dagu's DT does not have):
 *
 *   1. APR link up                      dagu_audio_boot_and_ping() when not already open
 *   2. AFE LPASS HW VOTE block 3        MACRO_BLOCK, retried on status 22 ADSP_ENOTREADY
 *   3. AFE LPASS HW VOTE block 4        DCODEC_BLOCK, ditto
 *   4. four Bolero MCLKs                VA_CORE / VA_CORE_2X / TX_CORE / TX_CORE_NPL at 19.2 MHz,
 *                                       per-clock fallback 9.6 MHz (bits 4..7 of clk_mask)
 *   5. map LPI TLMM + VA + TX macro     uncached, 0x033C0000 / 0x03370000 / 0x03220000
 *   6. VA macro                         CORE_ID read, MCLK, FS counter + FS broadcast
 *   7. TX macro                         MCLK, FS counter
 *   8. `swr2` + WCD938x                 DaguSwrWcd: LPI GPIO 0/1/2, master init, enumeration,
 *                                       chip ID and the 21-step codec init. GPIO 6/7/8/9 are NOT
 *                                       driven: the DMIC copper on this board is empty
 *   9. DEC0/DEC1 -> SWR_MIC(ADCn)       single debug: ADCn (MICBIASn 2750 mV, code 12 = +18.0 dB)
 *                                       -> DEC0; HAL dual: ADC4/AMIC5 (MICBIAS3) -> DEC0 (ch0 Top)
 *                                       + ADC1/AMIC1 (MICBIAS1) -> DEC1 (ch1 Main). Both:
 *                                       ADC_MUXn_CFG1 = SWR_MIC, CFG0 = SWR_MICn, AMIC path
 *                                       cfg (ADC_DMIC_SEL = 0, 75 Hz HPF), TX_VOL_CTL = 0 dB,
 *                                       100 ms, unmute
 * Capture (`audio.mic`, single ADC, 2 s default; the HAL's 2ch path is DaguAudioStream.cpp):
 *
 *   10. CODEC_DMA_CONFIG                port 0xB037 / 48 kHz / 16 bit / 1 ch / mask 1 << 2
 *   11. DEVICE_START
 *   12. ADM DEVICE_OPEN_V5              LIVE_REC, 1 ch, 16 bit, 48 kHz -> copp_id
 *   13. ASM OPEN_READ_V3                session 2 / stream 1
 *   14. ASM SHARED_MEM_MAP_REGIONS      32 KiB temporary buffer, `pa | (1 << 32)`
 *   15. ASM ENC_CFG_PCM_V2              1 ch / 16 bit / 48 kHz
 *   16. ADM MATRIX_MAP_V5               MATRIX_AUDIO_TX, session 2 -> copp
 *   17. ASM SESSION_RUN_V2
 *   18. READ_V2 x N                     four in flight, eight 960 B slots, seq n + 1, one
 *                                       READ_DONE_V2 per 10 ms period, `dc civac` before each
 *                                       read and `dc ivac` before reading the slot back
 *   19. teardown                        ASM CLOSE, MEM_UNMAP, ADM CLOSE, DEVICE_STOP, free
 *
 * Every command is one request/answer through DaguAudioLink.cpp's dagu_audio_link_send_apr();
 * the read completions arrive through dagu_audio_link_pop_read_done(). APR tokens of this unit
 * start at 0x40000, disjoint from the probe (DaguAudioLink), Phase C (0x20000) and Phase D, so a
 * concurrent tone can never have its reply stolen by a mic transaction.
 *
 * D-019: "types.h" spellings only, DebugUtil v2 only (TAG_AUDIO / AUDIO_DMIC), no kprintf/IOLog,
 * no static constructor -- every file-scope object below is a zero-initialised POD. */
#include "types.h"
#include "DaguAudioMic.h"
#include "mmio/DaguMmio.h"   /* package/core/Common/mmio: the one register/cache primitive */
#include "time/DaguTime.h"   /* package/core/Common/time: the shared millisecond clock */

/* ---------------------------------------------------------------------------------------------
 * Pure register arithmetic. No IOKit, no APR, no globals: the host test links this half of the
 * file directly (package/Audio/tests/audio_mic_test.cpp).
 * ------------------------------------------------------------------------------------------- */

UINT32 dagu_bolero_dmic_ctl_value(UINT32 div_code, BOOL enable)
{
    /* CDC_DMIC_CTL: bit 0 ENABLE, bits 3:1 DIV. DIV_2P4M = 2 => 0x04 | 0x01 = 0x05. */
    return ((div_code & 0x7u) << 1) | (enable ? 1u : 0u);
}

UINT32 dagu_bolero_tx_mux_cfg0_update(UINT32 prev, UINT32 dmic_idx)
{
    /* CDC_TX_INP_MUX_ADC_MUX2_CFG0 bits 7:4: 0 = no input, 1..4 = DMIC0..DMIC3. */
    const UINT32 idx = (dmic_idx <= 3u) ? dmic_idx : 0u;
    return (prev & ~0xF0u) | (((idx + 1u) & 0xFu) << 4);
}

UINT32 dagu_bolero_tx_mux_cfg1_update(UINT32 prev)
{
    /* CDC_TX_INP_MUX_ADC_MUX2_CFG1 bits 1:0: 0 = MSM_DMIC. */
    return prev & ~0x3u;
}

UINT32 dagu_bolero_tx_path_ctl_value(UINT32 prev, BOOL clk_en, BOOL mute)
{
    /* CDC_TX2_TX_PATH_CTL bits 5:0 = clock enable (0x20) | mute (0x10) | rate code (0x04 =
     * 48 kHz). Everything above bit 5 belongs to another field and is preserved. */
    return (prev & ~0x3Fu) | (clk_en ? 0x20u : 0u) | (mute ? 0x10u : 0u) | 0x04u;
}

UINT32 dagu_bolero_tx_path_cfg0_update(UINT32 prev)
{
    /* CDC_TX2_TX_PATH_CFG0: bit 7 ADC_DMIC_SEL = 1, bits 6:5 HPF = 1 (75 Hz), bits 2:1
     * ADC_MODE = 0. 0xA0 is the fixed part; 0xE6 is everything this function owns. */
    return (prev & ~0xE6u) | 0xA0u;
}

UINT32 dagu_bolero_tx_vol_ctl_value(INT32 gain_db)
{
    /* CDC_TXx_TX_VOL_CTL is a signed 8-bit 1 dB/code gain: 0x00 = 0 dB, 0x0C = +12 dB (the
     * noise-floor bug), 0xAC = -84 dB (what the vendor mute helper writes). Clamp rather than
     * wrap so a bad call can never turn a mute into +124 dB. */
    INT32 db = gain_db;
    if (db < -128) db = -128;
    if (db > 127) db = 127;
    return (UINT32)(UINT8)db;
}

UINT32 dagu_bolero_tx_mux_cfg1_swr_mic(UINT32 prev)
{
    /* CDC_TX_INP_MUX_ADC_MUX2_CFG1 bits 1:0: 1 = SWR_MIC (0 = MSM_DMIC, the DMIC helper's value). */
    return (prev & ~0x3u) | 0x1u;
}

UINT32 dagu_bolero_tx_mux_cfg0_swr_mic(UINT32 prev, UINT32 adc_idx)
{
    /* CDC_TX_INP_MUX_ADC_MUX2_CFG0 bits 3:0 index the vendor's `smic_mux_text[]`
     * (tx-macro.c:1383-1387):
     *     0     = ZERO        <- no input at all; this is NOT ADC1
     *     1..4  = ADC0..ADC3  <- the WCD938x's ADC1..ADC4 (BOLERO_ADC0 = 1, tx-macro.c:641)
     *     5..12 = SWR_DMIC0..SWR_DMIC7
     * So the field is 1-based and `adc_idx + 1` is the codec ADC the decimator must listen to.
     * Writing `adc_idx` directly (the v18c code) selected ZERO for mic 0 and pushed mic 1/2/3 one
     * channel up -- the Bolero TX decimator was never fed, which is the second half of why
     * `audio.mic 0..3` still read all zeroes. The DMIC selector in bits 7:4 is left alone. */
    const UINT32 idx = (adc_idx <= 3u) ? adc_idx : 0u;
    return (prev & ~0x0Fu) | ((idx + 1u) & 0x0Fu);
}

UINT32 dagu_bolero_tx_path_cfg0_amic(UINT32 prev)
{
    /* CDC_TX2_TX_PATH_CFG0: bit 7 ADC_DMIC_SEL = 0 (AMIC / SWR_MIC, not a DMIC pad), bits 6:5
     * HPF = 1 (75 Hz), bits 2:1 ADC_MODE = 0. 0x20 is the fixed part; 0xE6 is everything this
     * function owns. */
    return (prev & ~0xE6u) | 0x20u;
}

UINT32 dagu_bolero_lpi_clk_cfg(VOID)
{
    /* LPI TLMM CTL: func 1 = 1 << 2, 8 mA drive = 3 << 6, output enable = 1 << 9. */
    return 0x2C4u;
}

UINT32 dagu_bolero_lpi_clk_val(VOID)
{
    /* LPI TLMM VAL: 0 = low, 1 = high, 2 = OUT_HIGH (drive the pad high, no toggling). */
    return 0x002u;
}

UINT32 dagu_bolero_lpi_data_cfg(VOID)
{
    /* Same func/drive as the clock pad, but input: no output enable. */
    return 0x0C4u;
}

UINT32 dagu_bolero_tx_dec_offset(UINT32 dec_idx)
{
    /* DEC n register block: CDC_TX2_TX_* at 0x0400 + 0x80 * n (DEC0 = 0x0400, DEC2 = 0x0500). */
    return 0x0400u + 0x80u * dec_idx;
}

UINT32 dagu_bolero_tx_mux_offset(UINT32 dec_idx)
{
    /* DEC n ADC input mux: CDC_TX_INP_MUX_ADC_MUXn_CFG0 at 0x0100 + 8 * n (DEC0 = 0x0100). */
    return 0x0100u + 8u * dec_idx;
}

UINT32 dagu_audio_mic_clamp_dmic(UINT32 idx)
{
    /* DAGU_AUDIO_MIC_DMIC_COUNT is 4; anything else falls back to DMIC0, exactly like the
     * reference's `if (dmicIdx > 3u) dmicIdx = 0u;`. */
    return (idx > 3u) ? 0u : idx;
}

UINT32 dagu_audio_mic_dual_adc_for_dec(UINT32 dec_idx)
{
    /* HAL channel order -- ch0 Top is DEC0 and listens to SWR ADC3 (WCD ADC4/INP5/AMIC5);
     * ch1 Main is DEC1 and listens to SWR ADC0 (WCD ADC1/INP1/AMIC1).
     * This ch0=Top(AMIC5/DEC0), ch1=Main(AMIC1/DEC1) order is deliberately aligned with Apple
     * J120 AUBeam2 (bit0=top, bit1=back). It is the reverse of Android's handset-dmic-endfire
     * order; that reversal is intentional, not a channel swap bug. */
    if (dec_idx == 0u) return DAGU_AUDIO_MIC_DUAL_ADC_TOP;
    if (dec_idx == 1u) return DAGU_AUDIO_MIC_DUAL_ADC_MAIN;
    return 0xFFu;
}

VOID dagu_audio_mic_stats_init(DaguAudioMicSampleStats *st)
{
    if (!st) return;
    st->samples = 0u;
    st->nonzero = 0u;
    st->peak = 0;
    st->min_val = 32767;
    st->max_val = -32768;
    st->sum_abs = 0u;
    st->mean_abs = 0;
}

VOID dagu_audio_mic_stats_accumulate(DaguAudioMicSampleStats *st, const INT16 *pcm, UINT32 count)
{
    if (!st || !pcm || count == 0u) return;

    for (UINT32 i = 0u; i < count; ++i) {
        const INT32 sample = (INT32)pcm[i];
        /* abs(-32768) = 32768 does not fit INT16 but fits INT32, so the full-scale negative
         * sample is folded in here without a signed overflow (UBSan would flag the INT16 form). */
        const INT32 magnitude = (sample < 0) ? -sample : sample;

        if (sample < st->min_val) st->min_val = sample;
        if (sample > st->max_val) st->max_val = sample;
        if (sample != 0) ++st->nonzero;
        if (magnitude > st->peak) st->peak = magnitude;
        st->sum_abs += (UINT64)magnitude;
        ++st->samples;
    }

    st->mean_abs = (INT32)(st->sum_abs / (UINT64)st->samples);
}

#if defined(KERNEL) || defined(DAGU_AUDIO_KERNEL)

#include "DaguAudioLink.h"
#include "../board/DaguAudioBoard.h"
#include "../ipc/DaguQ6Apr.h"
#include "DaguSwrWcd.h"
#include "debug/DebugUtil.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <mach/mach_time.h>
#include <string.h>

/* Defined by DaguAudioStream.cpp (Phase D). Weak: this diagnostic must link and work even in an
 * archive that has no stream engine, and the check is only an advisory "is someone capturing?".
 * Same pattern DaguButtonsRuntime.cpp uses for the HID hook. */
extern "C" BOOL dagu_audio_stream_in_active(VOID) __attribute__((weak_import));

namespace {

/* ---------------------------------------------------------------------------------------------
 * Constants
 * ------------------------------------------------------------------------------------------- */
constexpr UINT32 kTokenBase = 0x40000u;       /* disjoint from Phase C's 0x20000 and the link's */
constexpr UINT32 kCommandTimeoutMs = 1000u;
constexpr UINT32 kTeardownTimeoutMs = 500u;
constexpr UINT32 kReadSendTimeoutMs = 500u;

/* APR_BASIC_RSP_RESULT status 22 is ADSP_ENOTREADY: the cold AFE has not been scheduled yet.
 * The reference retried this for 1000 ms on every vote; Phase D measured ~2.5 s on a cold boot,
 * so the budget here is 25 x 100 ms. */
constexpr UINT32 kNotReadyStatus = 22u;
constexpr UINT32 kNotReadyRetries = 25u;
constexpr UINT32 kNotReadyRetryMs = 100u;

/* Stage status values that mean "the transport never answered" / "answered something else". */
constexpr UINT32 kStatusTransport = 0xFFFFFFFFu;
constexpr UINT32 kStatusForeign = 0xFFFFFFFEu;

/* Bolero fields this unit writes verbatim. */
constexpr UINT32 kFsClkEnable = 0x03u;        /* FS_CNT_CONTROL: ENABLE | CLEAR */
constexpr UINT32 kFsReleaseClear = ~0x02u;    /* ... then release CLEAR with ENABLE still set */
constexpr INT32 kTxDigitalGainDb = 0;         /* TX_DECn Volume = 84 -> register 0x00 = 0 dB */

/* The WCD938x side of one select. The codec's ADC gain is 1.5 dB per code (0..20 = 0..+30.0 dB).
 * The board default is DAGU_AUDIO_MIC_DUAL_GAIN_CODE = 12 (+18.0 dB), the measured sweet spot
 * under the iPadOS J120 DSP chain's ~+20 dB digital makeup (stock Android's code 20 = +30.0 dB
 * was +12 dB hotter; the old endfire code 8 = +12.0 dB was 6 dB below this default).
 * `audio.mic gain [0..20]` tunes it live. 100 ms is tx-macro.c:46's analog-mic settle before the
 * decimator is unmuted. */
constexpr UINT32 kAmicSettleMs = 100u;

/* VA macro register offsets (lpass-va-macro.h). */
constexpr UINT32 kVaMclkControl = 0x0000u;    /* bit 0 MCLK_CONTROL_EN */
constexpr UINT32 kVaFsCntControl = 0x0004u;   /* bit 0 FS_CNT_EN, bit 1 FS_CNT_CLR */
constexpr UINT32 kVaTopCfg0 = 0x0080u;        /* bit 1 FS_BROADCAST_EN */
constexpr UINT32 kVaCoreId0 = 0x00C0u;
constexpr UINT32 kVaCoreId1 = 0x00C4u;
constexpr UINT32 kVaCoreId2 = 0x00C8u;

/* TX macro register offsets; the DEC block itself is addressed through the pure helpers. */
constexpr UINT32 kTxMclkControl = 0x0000u;    /* bit 0 MCLK_CONTROL_EN */
constexpr UINT32 kTxFsCntControl = 0x0004u;   /* bit 0 FS_CNT_EN */
constexpr UINT32 kTxFreqMclk = 0x0090u;       /* bit 0 FREQ_MCLK (9.6 MHz domain) */

/* Offsets inside one DEC block (DaguAudioMic.h spells out the per-decimator base). */
constexpr UINT32 kDecPathCtl = 0x0000u;
constexpr UINT32 kDecPathCfg0 = 0x0004u;
constexpr UINT32 kDecVolCtl = 0x000Cu;
constexpr UINT32 kDecPathSec2 = 0x0018u;
constexpr UINT32 kMuxCfg1Offset = 0x0004u;

/* Which MCLKs the hardware actually needs. Bit i = 19.2 MHz, bit i + 4 = 9.6 MHz fallback, so
 * 0x11 accepts VA_CORE_MCLK either way and 0x44 accepts TX_CORE_MCLK either way. */
constexpr UINT32 kVaClockMaskRequired = 0x11u;
constexpr UINT32 kTxClockMaskRequired = 0x44u;

/* The four Bolero core clocks in the order the reference enables them. */
const UINT32 kBoleroClocks[4] = {
    DAGU_AFE_CLK_ID_VA_CORE_MCLK,
    DAGU_AFE_CLK_ID_VA_CORE_2X_MCLK,
    DAGU_AFE_CLK_ID_TX_CORE_MCLK,
    DAGU_AFE_CLK_ID_TX_CORE_NPL_MCLK,
};

/* ---------------------------------------------------------------------------------------------
 * Windows, cache, time
 * ------------------------------------------------------------------------------------------- */
struct Window {
    IOMemoryMap *map = nullptr;
    volatile UINT8 *va = nullptr;
};

BOOL mapWindow(Window *window, UINT64 base, UINT64 bytes)
{
    if (!window) return false;
    if (window->map) {
        window->map->release();
        window->map = nullptr;
    }
    window->va = nullptr;
    /* IOKit signature: IOPhysicalAddress / IOByteCount are IOKit's own types. */
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)base, (IOByteCount)bytes, kIODirectionNone);
    if (!memory) return false;
    window->map = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();
    window->va = window->map
                     ? reinterpret_cast<volatile UINT8 *>(window->map->getVirtualAddress())
                     : nullptr;
    return window->va != nullptr;
}

/* The shared raw-VA accessor is the one store; the barrier is this block's existing ordering
 * contract (the next register write must not pass this one) and is applied here for every caller. */
UINT32 rd32(volatile UINT8 *base, UINT32 offset)
{
    return daguMmioVaRd32(base, offset);
}

VOID wr32(volatile UINT8 *base, UINT32 offset, UINT32 value)
{
    daguMmioVaWr32(base, offset, value);
    /* The macro must not see the next register write before this one lands (same barrier the
     * reference and DaguAudioTone.cpp use). */
    daguMmioBarrierFull();
}

UINT32 nowMs(VOID)
{
    return daguMs();
}

/* The capture buffer is cacheable and the ADSP writes it, so each slot needs `dc civac` before
 * the READ_V2 that points at it and `dc ivac` before the CPU reads the completion back. */
constexpr UINT32 kCacheCleanInvalidate = 1u;
constexpr UINT32 kCacheInvalidate = 2u;

VOID cacheRange(const VOID *p, UINTN len, UINT32 op)
{
    if (!p || !len) return;
    /* Clean+invalidate before handing a slot to the ADSP is the shared clean-to-PoC
     * (dc civac + dsb sy); invalidate-only before the CPU reads back is dc ivac and stays here. */
    if (op == kCacheCleanInvalidate) {
        daguMmioCleanToPoc(p, len);
        return;
    }
    UINT64 ctr = 0u;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const UINTN line = (UINTN)4u << ((ctr >> 16) & 15u);
    UINTPTR at = reinterpret_cast<UINTPTR>(p) & ~(line - 1u);
    const UINTPTR end = reinterpret_cast<UINTPTR>(p) + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; at < end; at += line) {
        if (op == kCacheInvalidate) {
            __asm__ volatile("dc ivac, %0" ::"r"(at) : "memory");
        } else {
            __asm__ volatile("dc cvac, %0" ::"r"(at) : "memory");
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* ---------------------------------------------------------------------------------------------
 * State (constant-initialised PODs: no static constructor)
 * ------------------------------------------------------------------------------------------- */
Window gLpiTlmm = {};
Window gVaMacro = {};
Window gTxMacro = {};

DaguAudioMicHwState gHw = {};

/* The ADC bitmask currently live on the WCD938x, so re-selecting the same set does not re-run
 * the whole codec program; 0xFFFFFFFF means "nothing enabled yet" (bit 0 is a legal state). */
UINT32 gWcdMicMask = 0xFFFFFFFFu;
/* Configured analog gain code (`audio.mic gain`) and the code last written to the live WCD938x
 * ADC set; 0xFFFFFFFF means "not written yet". Both are constant-initialised PODs. */
UINT32 gMicGainCode = DAGU_AUDIO_MIC_DUAL_GAIN_CODE;
UINT32 gWcdMicGainCode = 0xFFFFFFFFu;
DaguAudioMicTestResult gLast = {};

IOLock *gMicLock = nullptr;
volatile UINT32 gMicLockState = 0u;  /* 0 = not yet, 1 = allocating, 2 = ready, 3 = failed */
volatile UINT32 gMicLockWarned = 0u;
volatile UINT32 gCaptureBusy = 0u;
volatile UINT32 gTokenSeq = 0u;

UINT32 nextToken(VOID)
{
    return kTokenBase + __atomic_add_fetch(&gTokenSeq, 1u, __ATOMIC_RELAXED);
}

/* Allocates gMicLock exactly once. The losing racer waits for the winner's IOLockAlloc()
 * (microseconds) instead of proceeding half-initialised; a sticky failure keeps unlock a no-op. */
BOOL ensureMicLock(VOID)
{
    for (;;) {
        const UINT32 state = __atomic_load_n(&gMicLockState, __ATOMIC_ACQUIRE);
        if (state == 2u) return true;
        if (state == 3u) return false;
        if (state == 0u) {
            UINT32 expected = 0u;
            if (__atomic_compare_exchange_n(&gMicLockState, &expected, 1u, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                IOLock *fresh = IOLockAlloc();
                gMicLock = fresh;
                __atomic_store_n(&gMicLockState, fresh ? 2u : 3u, __ATOMIC_RELEASE);
                return fresh != nullptr;
            }
            continue;
        }
        IOSleep(1u);
    }
}

VOID lockMic(VOID)
{
    if (!ensureMicLock()) {
        if (__atomic_exchange_n(&gMicLockWarned, 1u, __ATOMIC_ACQ_REL) == 0u) {
            LOG_ERROR(TAG_AUDIO, AUDIO_DMIC, "mic: IOLockAlloc failed, setup unguarded\n");
        }
        return;
    }
    IOLockLock(gMicLock);
}

VOID unlockMic(VOID)
{
    if (gMicLock) IOLockUnlock(gMicLock);
}

/* ---------------------------------------------------------------------------------------------
 * APR helpers
 * ------------------------------------------------------------------------------------------- */

/* Builds a DaguAprMsg view over a reply payload so the shared decoders apply unchanged. */
VOID replyView(UINT32 opcode, const UINT8 *payload, UINTN length, DaguAprMsg *msg)
{
    if (!msg) return;
    *msg = {};
    msg->opcode = opcode;
    msg->payload = payload;
    msg->payload_size = (UINT32)length;
}

/* One command, one answer. A basic response reports its APR status; a real response copies the
 * payload into rsp for the caller's decoder. `statusOut` receives the APR status, or one of the
 * two synthetic kStatus* values when no usable answer came back. */
INT32 sendCommand(UINT32 token, const UINT8 *packet, UINT32 length, UINT32 expectedOpcode,
                  UINT32 timeout_ms, UINT32 *statusOut, UINT32 *opcodeOut, UINT8 *rsp,
                  UINTN rspCap, UINTN *rspLen)
{
    UINT32 opcode = 0u;
    UINT32 status = 0u;
    UINTN copied = 0u;

    if (statusOut) *statusOut = 0u;
    if (rspLen) *rspLen = 0u;

    const INT32 rc = dagu_audio_link_send_apr(packet, length, token, timeout_ms, &opcode,
                                              &status, rsp, rspCap, &copied);
    if (opcodeOut) *opcodeOut = opcode;
    if (rspLen) *rspLen = copied;

    if (rc != DaguAudioLinkOk) {
        if (statusOut) *statusOut = kStatusTransport;
        LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "mic: token=%u len=%u rc=%d (link)\n", (unsigned)token,
                  (unsigned)length, (int)rc);
        return DaguAudioMicLinkError;
    }

    if (opcode == DAGU_APR_BASIC_RSP_RESULT) {
        if (statusOut) *statusOut = status;
        if (status != 0u) {
            LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "mic: token=%u rejected status=%u\n",
                      (unsigned)token, (unsigned)status);
            return DaguAudioMicAdspError;
        }
        return DaguAudioMicOk;
    }

    if (expectedOpcode != 0u && opcode != expectedOpcode) {
        if (statusOut) *statusOut = kStatusForeign;
        LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "mic: token=%u answered 0x%x, wanted 0x%x\n",
                  (unsigned)token, (unsigned)opcode, (unsigned)expectedOpcode);
        return DaguAudioMicLinkError;
    }

    return DaguAudioMicOk;
}

INT32 basicCommand(UINT32 token, const UINT8 *packet, UINT32 length, UINT32 *statusOut)
{
    return sendCommand(token, packet, length, 0u, kCommandTimeoutMs, statusOut, nullptr, nullptr,
                       0u, nullptr);
}

/* AFE_CMD_LPASS_HW_VOTE. The answer is AFE_CMDRSP_LPASS_HW_VOTE carrying an opaque client
 * handle; a cold ADSP instead answers APR_BASIC_RSP_RESULT / 22 until the AFE is scheduled. */
INT32 voteBlock(UINT32 block, UINT32 *handle)
{
    for (UINT32 attempt = 0u; attempt <= kNotReadyRetries; ++attempt) {
        UINT8 pkt[128];
        UINT8 rsp[64];
        UINT32 status = 0u;
        UINT32 opcode = 0u;
        UINTN rspLen = 0u;
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6afe_build_lpass_hw_vote(pkt, (UINT32)sizeof pkt, token, block,
                                                             "lpass");
        if (length == 0u) return DaguAudioMicArgument;

        const INT32 rc = sendCommand(token, pkt, length, DAGU_AFE_CMDRSP_LPASS_HW_VOTE,
                                     kCommandTimeoutMs, &status, &opcode, rsp, sizeof rsp,
                                     &rspLen);
        if (rc == DaguAudioMicOk) {
            DaguAprMsg msg;
            DaguAprAfeVoteRsp vote = {};
            replyView(opcode, rsp, rspLen, &msg);
            if (dagu_apr_decode_afe_vote_rsp(&msg, &vote) != 0) {
                LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: vote block=%u answered malformed\n",
                         (unsigned)block);
                return DaguAudioMicLinkError;
            }
            if (handle) *handle = vote.client_handle;
            LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "mic: vote block=%u handle=0x%x\n", (unsigned)block,
                      (unsigned)vote.client_handle);
            return DaguAudioMicOk;
        }

        const BOOL notReady = (rc == DaguAudioMicAdspError && status == kNotReadyStatus);
        if (!notReady || attempt == kNotReadyRetries) {
            LOG_WARN(TAG_AUDIO, AUDIO_DMIC,
                     "mic: vote block=%u refused rc=%d status=%u after %u tries\n", (unsigned)block,
                     (int)rc, (unsigned)status, (unsigned)(attempt + 1u));
            return (notReady ? DaguAudioMicVote : rc);
        }
        LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "mic: vote block=%u ADSP_ENOTREADY, retry %u\n",
                  (unsigned)block, (unsigned)(attempt + 1u));
        IOSleep(kNotReadyRetryMs);
    }
    return DaguAudioMicVote;
}

/* AFE_SVC_CMD_SET_PARAM clock set. `retryNotReady` is used for the very first Bolero clock,
 * where a cold AFE is expected to stall; the fallback 9.6 MHz attempt does not retry (a status
 * 22 there means the whole clock root is not ready, and the 19.2 MHz pass already waited). */
INT32 setBoleroClock(UINT32 clk_id, UINT32 freq_hz, BOOL retryNotReady)
{
    for (UINT32 attempt = 0u;; ++attempt) {
        UINT8 pkt[128];
        UINT32 status = 0u;
        const UINT32 token = nextToken();
        const UINT32 length =
            dagu_q6afe_build_clock_set(pkt, (UINT32)sizeof pkt, token, clk_id, freq_hz, 1u);
        if (length == 0u) return DaguAudioMicArgument;

        const INT32 rc = sendCommand(token, pkt, length, 0u, kCommandTimeoutMs, &status, nullptr,
                                     nullptr, 0u, nullptr);
        if (rc == DaguAudioMicOk) return DaguAudioMicOk;
        if (!retryNotReady || rc != DaguAudioMicAdspError || status != kNotReadyStatus ||
            attempt >= kNotReadyRetries) {
            return rc;
        }
        IOSleep(kNotReadyRetryMs);
    }
}

/* ---------------------------------------------------------------------------------------------
 * The Bolero / LPI setup
 * ------------------------------------------------------------------------------------------- */

/* Step 4: the four core MCLKs. Bit i set = clock i at 19.2 MHz; bit i + 4 = it only came up at
 * the 9.6 MHz fallback root. VA_CORE_MCLK and TX_CORE_MCLK are mandatory. */
INT32 enableClocksLocked(VOID)
{
    UINT32 mask = 0u;
    for (UINT32 i = 0u; i < 4u; ++i) {
        INT32 rc = setBoleroClock(kBoleroClocks[i], DAGU_BOLERO_MCLK_HZ, i == 0u);
        if (rc != DaguAudioMicOk) {
            rc = setBoleroClock(kBoleroClocks[i], DAGU_BOLERO_MCLK_FALLBACK_HZ, false);
            if (rc == DaguAudioMicOk) {
                mask |= 1u << (i + 4u);
                LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "mic: clk 0x%x fell back to %u Hz\n",
                          (unsigned)kBoleroClocks[i], (unsigned)DAGU_BOLERO_MCLK_FALLBACK_HZ);
            } else {
                LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: clk 0x%x unavailable rc=%d\n",
                         (unsigned)kBoleroClocks[i], (int)rc);
            }
        } else {
            mask |= 1u << i;
        }
    }
    gHw.clk_mask = mask;

    if ((mask & kVaClockMaskRequired) == 0u || (mask & kTxClockMaskRequired) == 0u) {
        LOG_ERROR(TAG_AUDIO, AUDIO_DMIC, "mic: core clocks missing mask=0x%x\n", (unsigned)mask);
        return DaguAudioMicClock;
    }
    return DaguAudioMicOk;
}

/* Step 5: the three register windows. Uncached, because a cached macro read would not reach the
 * block and a cached write could be dropped by the gating. */
INT32 mapWindowsLocked(VOID)
{
    if (!mapWindow(&gLpiTlmm, DAGU_LPASS_LPI_TLMM_BASE, DAGU_LPASS_LPI_TLMM_SIZE) ||
        !mapWindow(&gVaMacro, DAGU_LPASS_VA_MACRO_BASE, DAGU_LPASS_VA_MACRO_SIZE) ||
        !mapWindow(&gTxMacro, DAGU_LPASS_TX_MACRO_BASE, DAGU_LPASS_TX_MACRO_SIZE)) {
        LOG_ERROR(TAG_AUDIO, AUDIO_DMIC, "mic: window map failed lpi=%p va=%p tx=%p\n",
                  (void *)gLpiTlmm.va, (void *)gVaMacro.va, (void *)gTxMacro.va);
        return DaguAudioMicMap;
    }
    return DaguAudioMicOk;
}


/* Step 6: VA macro. MCLK on, FS counter enabled then cleared, FS broadcast on. CORE_ID_0..2
 * identify the block revisions in the diagnostic log. The DMIC0/1 dividers are deliberately left
 * alone: the DMIC pads have no copper on this board, so only the FS domain matters here. */
VOID configVaMacroLocked(VOID)
{
    const UINT32 id0 = rd32(gVaMacro.va, kVaCoreId0) & 0xFFu;
    const UINT32 id1 = rd32(gVaMacro.va, kVaCoreId1) & 0xFFu;
    const UINT32 id2 = rd32(gVaMacro.va, kVaCoreId2) & 0xFFu;
    gHw.va_core_id = (id0 << 16) | (id1 << 8) | id2;

    wr32(gVaMacro.va, kVaMclkControl, rd32(gVaMacro.va, kVaMclkControl) | 0x01u);
    wr32(gVaMacro.va, kVaFsCntControl, rd32(gVaMacro.va, kVaFsCntControl) | kFsClkEnable);
    wr32(gVaMacro.va, kVaFsCntControl,
         (rd32(gVaMacro.va, kVaFsCntControl) & kFsReleaseClear) | 0x01u);
    wr32(gVaMacro.va, kVaTopCfg0, rd32(gVaMacro.va, kVaTopCfg0) | 0x02u);
}

/* Step 7: TX macro MCLK / FS counter. FREQ_MCLK stays at its default 9.6 MHz domain, which is
 * what the DEC 48 kHz path needs. */
VOID configTxMacroLocked(VOID)
{
    wr32(gTxMacro.va, kTxFreqMclk, rd32(gTxMacro.va, kTxFreqMclk) | 0x01u);
    wr32(gTxMacro.va, kTxMclkControl, rd32(gTxMacro.va, kTxMclkControl) | 0x01u);
    wr32(gTxMacro.va, kTxFsCntControl, rd32(gTxMacro.va, kTxFsCntControl) | 0x01u);
}

/* Step 9a: the codec half of a select -- MICBIASn at 2750 mV, ADCn mux/mode/gain and the TX
 * data ports, all over `swr2` (DaguSwrWcd). gWcdMicMask caches the live ADC set so re-selecting
 * the same set does not re-run the codec program; dagu_wcd938x_enable_mics() replaces a
 * previously enabled set cleanly on its own. */
INT32 wcdMicLocked(UINT32 adc_mask)
{
    const UINT32 gain = dagu_wcd938x_adc_gain_code(gMicGainCode);

    if (adc_mask == gWcdMicMask) {
        if (gain == gWcdMicGainCode) return DaguAudioMicOk;
        /* Same ADC set, new gain: live-update ANA_TX_CHn[4:0] only, never the DP ports. */
        const INT32 setRc = dagu_wcd938x_set_mic_gain(gain);
        if (setRc != DaguWcdOk) return DaguAudioMicCodec;
        gWcdMicGainCode = gain;
        gHw.gain_code = gain;
        return DaguAudioMicOk;
    }

    const INT32 rc = dagu_wcd938x_enable_mics(adc_mask, gain);
    if (rc != DaguWcdOk) {
        DaguWcdProbeState wcd = {};
        gWcdMicMask = 0xFFFFFFFFu;
        gWcdMicGainCode = 0xFFFFFFFFu;
        dagu_wcd938x_get_state(&wcd);
        LOG_ERROR(TAG_AUDIO, AUDIO_DMIC,
                  "mic: wcd adc_mask=0x%x rc=%d stage=%d probed=%u chip=%02x%02x%02x%02x\n",
                  (unsigned)adc_mask, (int)rc, (int)wcd.last_stage, wcd.probed ? 1u : 0u,
                  wcd.chip_id[0], wcd.chip_id[1], wcd.chip_id[2], wcd.chip_id[3]);
        return DaguAudioMicCodec;
    }

    gWcdMicMask = adc_mask;
    gWcdMicGainCode = gain;
    LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC,
              "mic: wcd adc_mask=0x%x gain_code=%u (%d.%02d dB) enabled\n", (unsigned)adc_mask,
              (unsigned)gain, (int)(dagu_wcd938x_adc_gain_mdb(gain) / 1000),
              (int)((dagu_wcd938x_adc_gain_mdb(gain) % 1000) / 10));
    return DaguAudioMicOk;
}

/* Mute one Bolero decimator before touching any of its routing registers. */
VOID muteDecLocked(UINT32 dec_idx)
{
    const UINT32 dec = dagu_bolero_tx_dec_offset(dec_idx);
    volatile UINT8 *base = gTxMacro.va;
    wr32(base, dec + kDecPathCtl, dagu_bolero_tx_path_ctl_value(rd32(base, dec), false, true));
}

/* Point DECn at SWR_MIC(adc_idx): SWR_MIC in ADC_MUXn_CFG1, smic_mux_text[adc+1] in
 * ADC_MUXn_CFG0 (1-based: 1..4 == the codec's ADC1..4), the AMIC path cfg (ADC_DMIC_SEL = 0,
 * 75 Hz HPF), clock on muted, the vendor 2 -> 1 HPF zero-gate toggle (2 ms + 6 ms), and TX_VOL_CTL
 * at 0 dB. The caller has already muted this decimator and unmutes it after the analog settle. */
INT32 programDecMuxPathLocked(UINT32 dec_idx, UINT32 adc_idx)
{
    const UINT32 dec = dagu_bolero_tx_dec_offset(dec_idx);
    const UINT32 mux = dagu_bolero_tx_mux_offset(dec_idx);
    volatile UINT8 *base = gTxMacro.va;

    /* ADC_MUXn_CFG1: SWR_MIC (0b01) instead of MSM_DMIC. */
    wr32(base, mux + kMuxCfg1Offset,
         dagu_bolero_tx_mux_cfg1_swr_mic(rd32(base, mux + kMuxCfg1Offset)));

    /* ADC_MUXn_CFG0: smic_mux_text[adc_idx + 1], i.e. ADC0..ADC3 == the codec's ADC1..4.
     * The field is 1-based; 0 means ZERO (no input). */
    wr32(base, mux, dagu_bolero_tx_mux_cfg0_swr_mic(rd32(base, mux), adc_idx));

    /* AMIC path: ADC_DMIC_SEL = 0 with the 75 Hz HPF. */
    wr32(base, dec + kDecPathCfg0,
         dagu_bolero_tx_path_cfg0_amic(rd32(base, dec + kDecPathCfg0)));

    /* clock on, still muted. */
    wr32(base, dec + kDecPathCtl, dagu_bolero_tx_path_ctl_value(rd32(base, dec), true, true));

    /* HPF zero-gate, the vendor's 2 -> 1 toggle (tx-macro.c:509-525 for the AMIC path and
     * :1076-1091 for the DMIC one). Both do `update_bits(SEC2, 0x03, 0x02)`, wait one gate period
     * for the sample rate, then `update_bits(SEC2, 0x03, 0x01)`. The AMIC branch never writes
     * 0x00 in between: the gate has to pass through 0b10, or the HPF settles on a zero input and
     * the decimator emits silence. 48 kHz wants usleep(20..21), i.e. well under one IOSleep tick,
     * so the 6 ms below is the conservative form of the same wait the vendor makes. */
    wr32(base, dec + kDecPathSec2, (rd32(base, dec + kDecPathSec2) & ~0x3u) | 0x2u);
    IODelay(25u);
    wr32(base, dec + kDecPathSec2, (rd32(base, dec + kDecPathSec2) & ~0x3u) | 0x1u);
    IOSleep(6);

    /* 0 dB: the stock endfire paths leave TX_DEC0/1 Volume at 84 = 0 dB. Never +12 dB (0x0C). */
    wr32(base, dec + kDecVolCtl, dagu_bolero_tx_vol_ctl_value(kTxDigitalGainDb));
    return DaguAudioMicOk;
}

VOID unmuteDecLocked(UINT32 dec_idx)
{
    const UINT32 dec = dagu_bolero_tx_dec_offset(dec_idx);
    volatile UINT8 *base = gTxMacro.va;
    wr32(base, dec + kDecPathCtl, rd32(base, dec + kDecPathCtl) & ~0x10u);
}

/* Step 9b: single-microphone diagnostic -- one WCD938x ADC into DEC0, DEC1 muted. */
INT32 selectDmicLocked(UINT32 dmic_idx)
{
    if (!gTxMacro.va) return DaguAudioMicMap;

    dmic_idx = dagu_audio_mic_clamp_dmic(dmic_idx);

    /* Mute both decimators so switching from the dual pair cannot leave DEC1 live. */
    muteDecLocked(0u);
    muteDecLocked(1u);

    /* Invalidate the cached route before the WCD program: if that program fails, the old
     * "dual is already live" state must not let a later setup_dual() skip reprogramming and
     * leave the hardware silent. */
    gHw.dual = false;
    gHw.adc_mask = 0u;
    gHw.gain_code = 0u;

    /* The codec channel must be live before the master's mux points at it. */
    const INT32 codec = wcdMicLocked(1u << dmic_idx);
    if (codec != DaguAudioMicOk) return codec;

    const INT32 rc = programDecMuxPathLocked(0u, dmic_idx);
    if (rc != DaguAudioMicOk) return rc;

    IOSleep(kAmicSettleMs);
    unmuteDecLocked(0u);

    gHw.dmic_idx = dmic_idx;
    gHw.dual = false;
    gHw.adc_mask = 1u << dmic_idx;
    gHw.gain_code = gMicGainCode;

    LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC,
              "mic: dec0 adc=%u gain_code=%u path_ctl=0x%x mux1=0x%x mux0=0x%x cfg0=0x%x "
              "vol=0x%x\n",
              (unsigned)dmic_idx, (unsigned)gMicGainCode,
              (unsigned)rd32(gTxMacro.va,
                             dagu_bolero_tx_dec_offset(0u) + kDecPathCtl),
              (unsigned)rd32(gTxMacro.va,
                             dagu_bolero_tx_mux_offset(0u) + kMuxCfg1Offset),
              (unsigned)rd32(gTxMacro.va, dagu_bolero_tx_mux_offset(0u)),
              (unsigned)rd32(gTxMacro.va,
                             dagu_bolero_tx_dec_offset(0u) + kDecPathCfg0),
              (unsigned)rd32(gTxMacro.va,
                             dagu_bolero_tx_dec_offset(0u) + kDecVolCtl));
    return DaguAudioMicOk;
}

/* Step 9b (dual): the native HAL 2ch pair -- ch0 Top (WCD ADC4/AMIC5) -> DEC0, ch1 Main
 * (WCD ADC1/AMIC1) -> DEC1. ch0=Top/ch1=Main deliberately follows Apple J120 AUBeam2
 * (bit0=top, bit1=back), the reverse of Android's endfire order. Both decimators get the same
 * AMIC path, 75 Hz HPF, HPF gate toggle, 0 dB digital gain, one 100 ms analog settle, then an
 * unmute together. */
INT32 selectDualLocked(VOID)
{
    if (!gTxMacro.va) return DaguAudioMicMap;

    muteDecLocked(0u);
    muteDecLocked(1u);

    /* Invalidate the cached route before the WCD program (same reason as the single path): a
     * failed dual enable must not look "already dual" to the next setup_dual() call. */
    gHw.dual = false;
    gHw.adc_mask = 0u;
    gHw.gain_code = 0u;

    const INT32 codec = wcdMicLocked(DAGU_AUDIO_MIC_DUAL_ADC_MASK);
    if (codec != DaguAudioMicOk) return codec;

    for (UINT32 dec = 0u; dec < DAGU_AUDIO_MIC_DUAL_DECIMATORS; ++dec) {
        const UINT32 adc = dagu_audio_mic_dual_adc_for_dec(dec);
        if (adc == 0xFFu) return DaguAudioMicArgument;
        const INT32 rc = programDecMuxPathLocked(dec, adc);
        if (rc != DaguAudioMicOk) return rc;
    }

    IOSleep(kAmicSettleMs);
    for (UINT32 dec = 0u; dec < DAGU_AUDIO_MIC_DUAL_DECIMATORS; ++dec) {
        unmuteDecLocked(dec);
    }

    gHw.dmic_idx = DAGU_AUDIO_MIC_DUAL_ADC_TOP;
    gHw.dual = true;
    gHw.adc_mask = DAGU_AUDIO_MIC_DUAL_ADC_MASK;
    gHw.gain_code = gMicGainCode;

    for (UINT32 dec = 0u; dec < DAGU_AUDIO_MIC_DUAL_DECIMATORS; ++dec) {
        LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC,
                  "mic: dec%u adc=%u gain_code=%u path_ctl=0x%x mux1=0x%x mux0=0x%x cfg0=0x%x "
                  "vol=0x%x\n",
                  (unsigned)dec, (unsigned)dagu_audio_mic_dual_adc_for_dec(dec),
                  (unsigned)gMicGainCode,
                  (unsigned)rd32(gTxMacro.va,
                                 dagu_bolero_tx_dec_offset(dec) + kDecPathCtl),
                  (unsigned)rd32(gTxMacro.va,
                                 dagu_bolero_tx_mux_offset(dec) + kMuxCfg1Offset),
                  (unsigned)rd32(gTxMacro.va, dagu_bolero_tx_mux_offset(dec)),
                  (unsigned)rd32(gTxMacro.va,
                                 dagu_bolero_tx_dec_offset(dec) + kDecPathCfg0),
                  (unsigned)rd32(gTxMacro.va,
                                 dagu_bolero_tx_dec_offset(dec) + kDecVolCtl));
    }
    return DaguAudioMicOk;
}

/* Steps 1..8 (link, votes, clocks, maps, VA/TX macro + swr2/WCD938x probe). Caller holds the mic
 * lock. Returns a DaguAudioMic* rc; on failure gHw.stage is negated at the stage that stopped. */
INT32 bringUpLocked(VOID)
{
    INT32 rc = DaguAudioMicOk;

    gHw.stage = DaguAudioMicStageLink;
    if (!dagu_audio_link_open()) {
        LOG_INFO(TAG_AUDIO, AUDIO_DMIC, "mic: APR link closed, booting the ADSP\n");
        rc = dagu_audio_boot_and_ping(nullptr);
        if (rc != 0 || !dagu_audio_link_open()) {
            if (rc == 0) rc = DaguAudioMicNotOpen;
            gHw.last_rc = rc;
            gHw.stage = -gHw.stage;
            LOG_ERROR(TAG_AUDIO, AUDIO_DMIC, "mic: ADSP unreachable rc=%d\n", (int)rc);
            return rc;
        }
    }

    do {
        /* ---- 2/3. the remote LPASS votes: no 0x032x/0x033x MMIO before these land ---- */
        gHw.stage = DaguAudioMicStageMacroVote;
        rc = voteBlock(DAGU_AFE_LPASS_HW_MACRO_BLOCK, &gHw.macro_vote_handle);
        if (rc != DaguAudioMicOk) break;

        gHw.stage = DaguAudioMicStageDcodecVote;
        rc = voteBlock(DAGU_AFE_LPASS_HW_DCODEC_BLOCK, &gHw.dcodec_vote_handle);
        if (rc != DaguAudioMicOk) break;

        /* ---- 4. the four Bolero core MCLKs ---- */
        gHw.stage = DaguAudioMicStageClocks;
        rc = enableClocksLocked();
        if (rc != DaguAudioMicOk) break;

        /* ---- 5. the register windows ---- */
        gHw.stage = DaguAudioMicStageMaps;
        rc = mapWindowsLocked();
        if (rc != DaguAudioMicOk) break;

        /* ---- 6. VA macro: CORE_ID, MCLK, FS counter + broadcast ---- */
        gHw.stage = DaguAudioMicStageVaMacro;
        configVaMacroLocked();

        /* ---- 7. TX macro MCLK / FS counter ---- */
        gHw.stage = DaguAudioMicStageTxMacro;
        configTxMacroLocked();

        /* ---- 8. `swr2` + the WCD938x: LPI GPIO 0/1/2, master init, slave enumeration, chip ID
         * and the codec init. DaguSwrWcd owns the pads and the codec, so it runs before a
         * decimator is pointed at one of its ADCs. A failure leaves the probe's own stage/rc in
         * `audio.wcd`, and va_core_id / clk_mask are already recorded for `audio.mic status`. */
        gHw.stage = DaguAudioMicStageSwrWcd;
        {
            DaguWcdProbeState wcd = {};
            rc = dagu_wcd938x_probe_and_init(gTxMacro.va, gLpiTlmm.va, &wcd);
            if (rc != DaguWcdOk) {
                LOG_ERROR(TAG_AUDIO, AUDIO_DMIC,
                          "mic: wcd938x probe failed rc=%d stage=%d hw=0x%x slv=%u dev=%u "
                          "gpio32=0x%x chip=%02x%02x%02x%02x\n",
                          (int)rc, (int)wcd.last_stage, (unsigned)wcd.hw_version,
                          wcd.slave_found ? 1u : 0u, (unsigned)wcd.dev_num,
                          (unsigned)wcd.gpio32_func, wcd.chip_id[0], wcd.chip_id[1],
                          wcd.chip_id[2], wcd.chip_id[3]);
                rc = DaguAudioMicCodec;
                break;
            }
        }
    } while (0);

    if (rc != DaguAudioMicOk) {
        gHw.last_rc = rc;
        gHw.stage = -gHw.stage;
        LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: setup failed rc=%d stage=%d\n", (int)rc,
                 (int)gHw.stage);
        return rc;
    }
    return DaguAudioMicOk;
}

/* Steps 1..9 for the single-microphone diagnostic. Caller holds the mic lock. */
INT32 setupLocked(UINT32 dmic_idx)
{
    dmic_idx = dagu_audio_mic_clamp_dmic(dmic_idx);

    INT32 rc = bringUpLocked();
    if (rc != DaguAudioMicOk) return rc;

    gHw.stage = DaguAudioMicStageDmic;
    rc = selectDmicLocked(dmic_idx);
    if (rc != DaguAudioMicOk) {
        gHw.last_rc = rc;
        gHw.stage = -gHw.stage;
        LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: setup failed rc=%d stage=%d\n", (int)rc,
                 (int)gHw.stage);
        return rc;
    }

    gHw.ready = true;
    gHw.last_rc = 0;
    LOG_INFO(TAG_AUDIO, AUDIO_DMIC, "mic: adc%u ready va=0x%06x clks=0x%x votes=0x%x/0x%x\n",
             (unsigned)dmic_idx, (unsigned)gHw.va_core_id, (unsigned)gHw.clk_mask,
             (unsigned)gHw.macro_vote_handle, (unsigned)gHw.dcodec_vote_handle);
    return DaguAudioMicOk;
}

/* Steps 1..9 for the native HAL dual-mic pair. Caller holds the mic lock. */
INT32 setupDualLocked(VOID)
{
    INT32 rc = bringUpLocked();
    if (rc != DaguAudioMicOk) return rc;

    gHw.stage = DaguAudioMicStageDmic;
    rc = selectDualLocked();
    if (rc != DaguAudioMicOk) {
        gHw.last_rc = rc;
        gHw.stage = -gHw.stage;
        LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: dual setup failed rc=%d stage=%d\n", (int)rc,
                 (int)gHw.stage);
        return rc;
    }

    gHw.ready = true;
    gHw.last_rc = 0;
    LOG_INFO(TAG_AUDIO, AUDIO_DMIC,
             "mic: dual ready ch0=AD%u(AMIC5) ch1=AD%u(AMIC1) adc_mask=0x%x va=0x%06x "
             "clks=0x%x votes=0x%x/0x%x\n",
             (unsigned)DAGU_AUDIO_MIC_DUAL_ADC_TOP, (unsigned)DAGU_AUDIO_MIC_DUAL_ADC_MAIN,
             (unsigned)DAGU_AUDIO_MIC_DUAL_ADC_MASK, (unsigned)gHw.va_core_id,
             (unsigned)gHw.clk_mask, (unsigned)gHw.macro_vote_handle,
             (unsigned)gHw.dcodec_vote_handle);
    return DaguAudioMicOk;
}

} /* namespace */

/* ---------------------------------------------------------------------------------------------
 * Public entry points
 * ------------------------------------------------------------------------------------------- */
INT32 dagu_audio_mic_hw_setup(UINT32 dmic_idx)
{
    dmic_idx = dagu_audio_mic_clamp_dmic(dmic_idx);
    lockMic();

    INT32 rc;
    if (gHw.ready) {
        /* From the dual pair or a different ADC, switch to single DEC0; the exact same single
         * selection is already live and needs no codec reprogramming. */
        const BOOL same = (!gHw.dual && gHw.dmic_idx == dmic_idx &&
                           gHw.adc_mask == (1u << dmic_idx));
        rc = same ? DaguAudioMicOk : selectDmicLocked(dmic_idx);
        if (rc == DaguAudioMicOk) gHw.last_rc = 0;
        else gHw.last_rc = rc;
    } else {
        rc = setupLocked(dmic_idx);
    }

    unlockMic();
    return rc;
}

INT32 dagu_audio_mic_hw_setup_dual(VOID)
{
    lockMic();

    INT32 rc;
    if (gHw.ready) {
        const BOOL same = (gHw.dual && gHw.adc_mask == DAGU_AUDIO_MIC_DUAL_ADC_MASK);
        rc = same ? DaguAudioMicOk : selectDualLocked();
        if (rc == DaguAudioMicOk) gHw.last_rc = 0;
        else gHw.last_rc = rc;
    } else {
        rc = setupDualLocked();
    }

    unlockMic();
    return rc;
}

INT32 dagu_audio_mic_select_dmic(UINT32 dmic_idx)
{
    /* HAL 2ch capture is live: a console single-mic select would mute DEC1 and silence the
     * recording, so refuse before touching the hardware. */
    if (dagu_audio_stream_in_active != nullptr && dagu_audio_stream_in_active()) {
        LOG_WARN(TAG_AUDIO, AUDIO_DMIC,
                 "mic: stream capture active, refusing single-mic select (adc=%u)\n",
                 (unsigned)dagu_audio_mic_clamp_dmic(dmic_idx));
        return DaguAudioMicBusy;
    }

    dmic_idx = dagu_audio_mic_clamp_dmic(dmic_idx);
    lockMic();

    INT32 rc;
    if (gHw.ready) {
        rc = selectDmicLocked(dmic_idx);
        gHw.last_rc = rc;
    } else {
        rc = setupLocked(dmic_idx);
    }

    unlockMic();
    return rc;
}

UINT32 dagu_audio_mic_get_gain_code(VOID)
{
    return __atomic_load_n(&gMicGainCode, __ATOMIC_ACQUIRE);
}

INT32 dagu_audio_mic_set_gain_code(UINT32 gain_code)
{
    const UINT32 clamped = dagu_wcd938x_adc_gain_code(gain_code);
    lockMic();
    __atomic_store_n(&gMicGainCode, clamped, __ATOMIC_RELEASE);
    INT32 rc = DaguAudioMicOk;
    if (gHw.ready && gHw.adc_mask != 0u) {
        const INT32 setRc = dagu_wcd938x_set_mic_gain(clamped);
        if (setRc == DaguWcdOk) {
            gWcdMicGainCode = clamped;
            gHw.gain_code = clamped;
        } else {
            rc = DaguAudioMicCodec;
        }
    }
    unlockMic();
    return rc;
}

BOOL dagu_audio_mic_hw_ready(VOID)
{
    return gHw.ready;
}

VOID dagu_audio_mic_get_hw_state(DaguAudioMicHwState *out)
{
    if (!out) return;
    lockMic();
    *out = gHw;
    unlockMic();
}

const DaguAudioMicTestResult *dagu_audio_mic_last_result(VOID)
{
    return &gLast;
}

INT32 dagu_audio_mic_capture_test(UINT32 dmic_idx, UINT32 duration_ms,
                                  DaguAudioMicTestResult *out)
{
    dmic_idx = dagu_audio_mic_clamp_dmic(dmic_idx);
    if (duration_ms == 0u) duration_ms = DAGU_AUDIO_MIC_DEFAULT_MS;
    if (duration_ms < DAGU_AUDIO_MIC_MIN_MS) duration_ms = DAGU_AUDIO_MIC_MIN_MS;
    if (duration_ms > DAGU_AUDIO_MIC_MAX_MS) duration_ms = DAGU_AUDIO_MIC_MAX_MS;

    if (__atomic_exchange_n(&gCaptureBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: another capture is running\n");
        if (out) *out = gLast;
        return DaguAudioMicBusy;
    }

    DaguAudioMicTestResult res = {};
    res.dmic_idx = dmic_idx;
    dagu_audio_mic_stats_init(&res.stats);

    const UINT32 startMs = nowMs();
    INT32 rc;

    if (dagu_audio_stream_in_active != nullptr && dagu_audio_stream_in_active()) {
        LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: the Phase D stream is capturing\n");
        res.rc = DaguAudioMicBusy;
        res.stage = DaguAudioMicStageIdle;
        res.elapsed_ms = nowMs() - startMs;
        gLast = res;
        __atomic_store_n(&gCaptureBusy, 0u, __ATOMIC_RELEASE);
        if (out) *out = res;
        return res.rc;
    }

    IOBufferMemoryDescriptor *pcm = nullptr;
    UINT8 *pcmVa = nullptr;
    UINT64 pcmPa = 0u;
    UINT64 dspAddr = 0u;
    UINT32 memHandle = 0u;
    UINT32 coppId = 0u;
    BOOL afeStarted = false;
    BOOL admOpened = false;
    BOOL asmOpened = false;
    BOOL memMapped = false;
    UINT8 pkt[128];
    UINT8 rsp[512];

    do {
        /* ---- the hardware: link, votes, clocks, macros, DEC0 ---- */
        rc = dagu_audio_mic_hw_setup(dmic_idx);
        if (rc != DaguAudioMicOk) {
            res.stage = gHw.stage; /* already negated by setupLocked */
            /* Keep the identity/clocks the setup did reach, so `audio.mic` and the `audio.wcd`
             * report still show the real VA core id and clock mask after a late-stage failure. */
            res.va_core_id = gHw.va_core_id;
            res.clk_mask = gHw.clk_mask;
            break;
        }
        res.va_core_id = gHw.va_core_id;
        res.clk_mask = gHw.clk_mask;

        /* ---- the temporary DMA buffer: 32 KiB, physically contiguous, below 4 GiB ----
         * One block for the whole capture; the read slots rotate inside it. The mask stops at bit
         * 31 because the 36-bit stream address in MEM_MAP/READ_V2 puts the stream tag in the high
         * word (`pa | (1 << 32)`), and dagu has more than 4 GiB of RAM. */
        res.stage = DaguAudioMicStageCdcCfg;
        pcm = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            (IOOptionBits)(kIODirectionInOut) | (IOOptionBits)kIOMemoryPhysicallyContiguous,
            (IOByteCount)DAGU_AUDIO_MIC_DMA_BYTES, 0xFFFFF000ULL);
        if (!pcm || pcm->prepare() != kIOReturnSuccess) {
            if (pcm) pcm->release();
            pcm = nullptr;
            LOG_ERROR(TAG_AUDIO, AUDIO_DMIC, "mic: %u-byte DMA buffer unavailable\n",
                      (unsigned)DAGU_AUDIO_MIC_DMA_BYTES);
            rc = DaguAudioMicNoMemory;
            break;
        }
        {
            addr64_t segment = 0u;
            pcmPa = pcm->getPhysicalSegment(0, &segment);
            pcmVa = static_cast<UINT8 *>(pcm->getBytesNoCopy());
        }
        if (!pcmVa || pcmPa == 0u ||
            (pcmPa + (UINT64)DAGU_AUDIO_MIC_DMA_BYTES) > 0x100000000ULL) {
            LOG_ERROR(TAG_AUDIO, AUDIO_DMIC, "mic: DMA buffer unusable pa=0x%llx va=%p\n",
                      (unsigned long long)pcmPa, (void *)pcmVa);
            rc = DaguAudioMicNoMemory;
            break;
        }
        memset(pcmVa, 0, DAGU_AUDIO_MIC_DMA_BYTES);
        cacheRange(pcmVa, DAGU_AUDIO_MIC_DMA_BYTES, kCacheCleanInvalidate);
        dspAddr = pcmPa | ((UINT64)DAGU_AUDIO_MIC_DSP_STREAM << DAGU_AUDIO_MIC_DSP_SID_SHIFT);
        LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "mic: dma pa=0x%llx va=%p dsp=0x%llx\n",
                  (unsigned long long)pcmPa, (void *)pcmVa, (unsigned long long)dspAddr);

        /* ---- 10. CODEC_DMA_CONFIG: 48 kHz / 16 bit / 1 ch, DEC0's channel selected ---- */
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6afe_build_cdc_dma_cfg(
                pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_MIC_PORT,
                DAGU_AUDIO_MIC_SAMPLE_RATE, (UINT16)DAGU_AUDIO_MIC_BITS,
                (UINT16)DAGU_AUDIO_MIC_CHANNELS, (UINT16)(1u << DAGU_BOLERO_DECIMATOR));
            if (length == 0u) {
                rc = DaguAudioMicArgument;
                break;
            }
            rc = basicCommand(token, pkt, length, nullptr);
            if (rc != DaguAudioMicOk) break;
        }

        /* ---- 11. DEVICE_START ---- */
        res.stage = DaguAudioMicStageStart;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6afe_build_device_start(
                pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_MIC_PORT, 1u);
            if (length == 0u) {
                rc = DaguAudioMicArgument;
                break;
            }
            rc = basicCommand(token, pkt, length, nullptr);
            if (rc != DaguAudioMicOk) break;
            afeStarted = true;
        }

        /* ---- 12. ADM: a LIVE_REC COPP on the capture endpoint ---- */
        res.stage = DaguAudioMicStageAdmOpen;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6adm_build_open_v5(
                pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_MIC_PORT,
                (UINT16)DAGU_ADM_COPP_OPEN_TX_LIVE, (UINT16)DAGU_AUDIO_MIC_CHANNELS,
                (UINT16)DAGU_AUDIO_MIC_BITS, DAGU_AUDIO_MIC_SAMPLE_RATE);
            UINT32 opcode = 0u;
            UINTN rspLen = 0u;
            if (length == 0u) {
                rc = DaguAudioMicArgument;
                break;
            }
            rc = sendCommand(token, pkt, length, DAGU_ADM_CMDRSP_DEVICE_OPEN_V5, kCommandTimeoutMs,
                             nullptr, &opcode, rsp, sizeof rsp, &rspLen);
            if (rc != DaguAudioMicOk) break;
            DaguAprMsg msg;
            DaguAprAdmOpenRsp adm = {};
            replyView(opcode, rsp, rspLen, &msg);
            if (dagu_apr_decode_adm_open_rsp(&msg, &adm) != 0) {
                LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: DEVICE_OPEN_V5 answer malformed\n");
                rc = DaguAudioMicLinkError;
                break;
            }
            if (adm.status != 0u) {
                LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: DEVICE_OPEN_V5 status=%u\n",
                         (unsigned)adm.status);
                rc = DaguAudioMicAdspError;
                break;
            }
            coppId = adm.copp_id;
            admOpened = true;
            LOG_DEBUG(TAG_AUDIO, AUDIO_DMIC, "mic: copp=0x%x\n", (unsigned)coppId);
        }

        /* ---- 13. ASM OPEN_READ_V3, session 2 / stream 1 ---- */
        res.stage = DaguAudioMicStageAsmOpen;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6asm_build_open_read_v3(
                pkt, (UINT32)sizeof pkt, token, (UINT8)DAGU_AUDIO_MIC_SESSION,
                (UINT8)DAGU_AUDIO_MIC_STREAM, (UINT16)DAGU_AUDIO_MIC_BITS);
            if (length == 0u) {
                rc = DaguAudioMicArgument;
                break;
            }
            rc = basicCommand(token, pkt, length, nullptr);
            if (rc != DaguAudioMicOk) break;
            asmOpened = true;
        }

        /* ---- 14. SHARED_MEM_MAP_REGIONS: the 32 KiB buffer ---- */
        res.stage = DaguAudioMicStageMemMap;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6asm_build_mem_map(pkt, (UINT32)sizeof pkt, token, dspAddr,
                                                           DAGU_AUDIO_MIC_DMA_BYTES);
            UINT32 opcode = 0u;
            UINTN rspLen = 0u;
            if (length == 0u) {
                rc = DaguAudioMicArgument;
                break;
            }
            rc = sendCommand(token, pkt, length, DAGU_ASM_CMDRSP_SHARED_MEM_MAP, kCommandTimeoutMs,
                             nullptr, &opcode, rsp, sizeof rsp, &rspLen);
            if (rc != DaguAudioMicOk) break;
            DaguAprMsg msg;
            DaguAprAsmMapRsp map = {};
            replyView(opcode, rsp, rspLen, &msg);
            if (dagu_apr_decode_asm_map_rsp(&msg, &map) != 0 || map.mem_map_handle == 0u) {
                LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: SHARED_MEM_MAP answered no handle\n");
                rc = DaguAudioMicLinkError;
                break;
            }
            memHandle = map.mem_map_handle;
            memMapped = true;
        }

        /* ---- 15. ENC_CFG_PCM_V2: 1 ch / 16 bit / 48 kHz ---- */
        res.stage = DaguAudioMicStageFormat;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6asm_build_enc_cfg_pcm_v2(
                pkt, (UINT32)sizeof pkt, token, (UINT8)DAGU_AUDIO_MIC_SESSION,
                (UINT8)DAGU_AUDIO_MIC_STREAM, (UINT16)DAGU_AUDIO_MIC_CHANNELS,
                (UINT16)DAGU_AUDIO_MIC_BITS, DAGU_AUDIO_MIC_SAMPLE_RATE);
            if (length == 0u) {
                rc = DaguAudioMicArgument;
                break;
            }
            rc = basicCommand(token, pkt, length, nullptr);
            if (rc != DaguAudioMicOk) break;
        }

        /* ---- 16. MATRIX_MAP_V5: session 2 -> the capture COPP ---- */
        res.stage = DaguAudioMicStageMatrix;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6adm_build_matrix_map_v5(
                pkt, (UINT32)sizeof pkt, token, DAGU_ADM_MATRIX_AUDIO_TX,
                (UINT16)DAGU_AUDIO_MIC_SESSION, (UINT16)coppId);
            if (length == 0u) {
                rc = DaguAudioMicArgument;
                break;
            }
            rc = basicCommand(token, pkt, length, nullptr);
            if (rc != DaguAudioMicOk) break;
        }

        /* ---- 17. SESSION_RUN_V2 and the READ_V2 loop ---- */
        res.stage = DaguAudioMicStageRun;
        {
            UINT32 asked = 0u;
            UINT32 got = 0u;
            UINT32 bytes = 0u;
            const UINT32 want = duration_ms / DAGU_AUDIO_MIC_PERIOD_MS;
            const UINT32 deadlineMs = duration_ms + DAGU_AUDIO_MIC_DEADLINE_SLACK_MS;

            dagu_audio_link_drain_read_done();

            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6asm_build_run_v2(
                pkt, (UINT32)sizeof pkt, token, (UINT8)DAGU_AUDIO_MIC_SESSION,
                (UINT8)DAGU_AUDIO_MIC_STREAM);
            if (length == 0u) {
                rc = DaguAudioMicArgument;
                break;
            }
            rc = basicCommand(token, pkt, length, nullptr);
            if (rc != DaguAudioMicOk) break;

            /* The deadline starts when the reads start, not when the capture started: a cold
             * ADSP spends several seconds in the votes and MCLK retries, and that budget must
             * not be charged against the read loop. */
            const UINT32 loopStartMs = nowMs();

            res.stage = DaguAudioMicStageRead;

            /* One 10 ms period: clean+invalidate the slot the ADSP is about to DMA into, then
             * hand the ADSP its DSP address and a fresh seq id. */
            auto askOne = [&](UINT32 period) -> BOOL {
                const UINT32 slot = period % DAGU_AUDIO_MIC_SLOTS;
                const UINT32 offset = slot * DAGU_AUDIO_MIC_SLOT_BYTES;
                cacheRange(pcmVa + offset, DAGU_AUDIO_MIC_SLOT_BYTES, kCacheCleanInvalidate);

                const UINT32 readToken = nextToken();
                const UINT32 readLength = dagu_q6asm_build_read_v2(
                    pkt, (UINT32)sizeof pkt, readToken, (UINT8)DAGU_AUDIO_MIC_SESSION,
                    (UINT8)DAGU_AUDIO_MIC_STREAM, dspAddr + offset, memHandle,
                    DAGU_AUDIO_MIC_SLOT_BYTES, period + 1u);
                if (readLength == 0u) return false;
                if (dagu_audio_link_send_raw(pkt, readLength, kReadSendTimeoutMs) !=
                    DaguAudioLinkOk) {
                    LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: READ_V2 seq=%u not queued\n",
                             (unsigned)(period + 1u));
                    return false;
                }
                ++asked;
                return true;
            };

            const UINT32 prime = (want < DAGU_AUDIO_MIC_IN_FLIGHT) ? want
                                                                   : DAGU_AUDIO_MIC_IN_FLIGHT;
            for (UINT32 i = 0u; i < prime; ++i) {
                if (!askOne(asked)) {
                    rc = DaguAudioMicNoDma;
                    break;
                }
            }

            while (rc == DaguAudioMicOk && got < want) {
                DaguAudioReadDoneEvent done = {};
                if (!dagu_audio_link_pop_read_done(&done)) {
                    if ((nowMs() - loopStartMs) >= deadlineMs) {
                        LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: read deadline hit at %u/%u\n",
                                 (unsigned)got, (unsigned)want);
                        rc = DaguAudioMicTimeout;
                        break;
                    }
                    (VOID)dagu_audio_link_pump();
                    IOSleep(2);
                    continue;
                }

                if (done.status != 0u) {
                    LOG_WARN(TAG_AUDIO, AUDIO_DMIC, "mic: READ_DONE seq=%u status=%u\n",
                             (unsigned)done.seq_id, (unsigned)done.status);
                    rc = DaguAudioMicDma;
                    break;
                }

                const UINT64 addr = ((UINT64)done.buf_addr_msw << 32) | (UINT64)done.buf_addr_lsw;
                if (addr >= dspAddr &&
                    (addr + (UINT64)DAGU_AUDIO_MIC_SLOT_BYTES) <=
                        (dspAddr + (UINT64)DAGU_AUDIO_MIC_DMA_BYTES)) {
                    const UINT32 slot =
                        (UINT32)((addr - dspAddr) / DAGU_AUDIO_MIC_SLOT_BYTES) %
                        DAGU_AUDIO_MIC_SLOTS;
                    UINT8 *slotVa = pcmVa + slot * DAGU_AUDIO_MIC_SLOT_BYTES;
                    cacheRange(slotVa, DAGU_AUDIO_MIC_SLOT_BYTES, kCacheInvalidate);

                    const UINT32 offset =
                        (done.offset < DAGU_AUDIO_MIC_SLOT_BYTES) ? (done.offset & ~1u) : 0u;
                    const UINT32 available = DAGU_AUDIO_MIC_SLOT_BYTES - offset;
                    const UINT32 periodBytes =
                        (done.total_size != 0u && done.total_size <= available) ? done.total_size
                                                                                : available;
                    dagu_audio_mic_stats_accumulate(
                        &res.stats, reinterpret_cast<const INT16 *>(slotVa + offset),
                        periodBytes / 2u);
                    bytes += periodBytes;
                } else {
                    LOG_WARN(TAG_AUDIO, AUDIO_DMIC,
                             "mic: READ_DONE addr=0x%llx outside the buffer\n",
                             (unsigned long long)addr);
                }

                ++got;
                res.asked = asked;
                res.got = got;
                res.bytes = bytes;

                if (asked < want && !askOne(asked)) {
                    rc = DaguAudioMicNoDma;
                    break;
                }
            }

            res.asked = asked;
            res.got = got;
            res.bytes = bytes;
            if (rc == DaguAudioMicOk && got == 0u) rc = DaguAudioMicNoDma;
            if (rc == DaguAudioMicOk && got < want) rc = DaguAudioMicTimeout;
        }

        if (rc == DaguAudioMicOk) res.stage = DaguAudioMicStageTeardown;
    } while (0);

    /* ---- 19. teardown, always in the reverse order of setup ---- */
    if (asmOpened) {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6asm_build_close(pkt, (UINT32)sizeof pkt, token,
                                                     (UINT8)DAGU_AUDIO_MIC_SESSION,
                                                     (UINT8)DAGU_AUDIO_MIC_STREAM);
        if (length != 0u) {
            (VOID)sendCommand(token, pkt, length, 0u, kTeardownTimeoutMs, nullptr, nullptr,
                              nullptr, 0u, nullptr);
        }
    }
    if (memMapped) {
        const UINT32 token = nextToken();
        const UINT32 length =
            dagu_q6asm_build_mem_unmap(pkt, (UINT32)sizeof pkt, token, memHandle);
        if (length != 0u) {
            (VOID)sendCommand(token, pkt, length, 0u, kTeardownTimeoutMs, nullptr, nullptr,
                              nullptr, 0u, nullptr);
        }
    }
    if (admOpened) {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6adm_build_close_v5(pkt, (UINT32)sizeof pkt, token,
                                                        (UINT16)DAGU_AUDIO_MIC_PORT,
                                                        (UINT16)coppId);
        if (length != 0u) {
            (VOID)sendCommand(token, pkt, length, 0u, kTeardownTimeoutMs, nullptr, nullptr,
                              nullptr, 0u, nullptr);
        }
    }
    if (afeStarted) {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6afe_build_device_start(
            pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_MIC_PORT, 0u);
        if (length != 0u) {
            (VOID)sendCommand(token, pkt, length, 0u, kTeardownTimeoutMs, nullptr, nullptr,
                              nullptr, 0u, nullptr);
        }
    }
    dagu_audio_link_drain_read_done();

    if (pcm) {
        pcm->complete();
        pcm->release();
    }

    res.rc = rc;
    if (rc != DaguAudioMicOk && res.stage > 0) res.stage = -res.stage;
    res.elapsed_ms = nowMs() - startMs;

    if (rc == DaguAudioMicOk) {
        res.stage = DaguAudioMicStageDone;
        gLast = res;
        LOG_INFO(TAG_AUDIO, AUDIO_DMIC,
                 "mic: ok dmic=%u %u ms periods=%u/%u bytes=%u nz=%u peak=%d min=%d max=%d "
                 "mean=%d clks=0x%x %u ms\n",
                 (unsigned)dmic_idx, (unsigned)duration_ms, (unsigned)res.got,
                 (unsigned)(duration_ms / DAGU_AUDIO_MIC_PERIOD_MS), (unsigned)res.bytes,
                 (unsigned)res.stats.nonzero, (int)res.stats.peak, (int)res.stats.min_val,
                 (int)res.stats.max_val, (int)res.stats.mean_abs, (unsigned)res.clk_mask,
                 (unsigned)res.elapsed_ms);
    } else {
        gLast = res;
        LOG_WARN(TAG_AUDIO, AUDIO_DMIC,
                 "mic: rc=%d stage=%d dmic=%u %u ms periods=%u/%u bytes=%u nz=%u peak=%d\n",
                 (int)res.rc, (int)res.stage, (unsigned)dmic_idx, (unsigned)res.elapsed_ms,
                 (unsigned)res.got, (unsigned)(duration_ms / DAGU_AUDIO_MIC_PERIOD_MS),
                 (unsigned)res.bytes, (unsigned)res.stats.nonzero, (int)res.stats.peak);
    }

    __atomic_store_n(&gCaptureBusy, 0u, __ATOMIC_RELEASE);
    if (out) *out = res;
    return rc;
}

#endif /* KERNEL || DAGU_AUDIO_KERNEL */

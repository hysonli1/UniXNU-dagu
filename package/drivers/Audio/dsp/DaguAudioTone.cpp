/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Phase C on dagu (Xiaomi Pad 6, SM8250-AC): the tertiary TDM tone engine. DaguAudioTone.h is
 * the map (signal chain, frame geometry, why the amplifier callbacks are ordered the way they
 * are); this file is the code, in one straight line:
 *
 *   1. TLMM WEST 133/134/135/137 -> mi2s2 sck/data0/ws/data1 (func 1, 1, 1, **3**)
 *   2. AFE_SVC_CMD_SET_PARAM        clk 0x204 = 6,144,000 Hz, enable = 1
 *   3. AFE_PORT_CMD_SET_PARAM_V2    AFE_PARAM_ID_TDM_CONFIG   (4 ch, 4 slots, 32-bit slots,
 *                                  16-bit samples, inverted sync, 1 BCLK data delay)
 *   4. AFE_PORT_CMD_SET_PARAM_V2    AFE_PARAM_ID_PORT_SLOT_MAPPING_CONFIG {0,4,8,12}
 *   5. AFE_PORT_CMD_DEVICE_START    port 0x9020 -> BCLK/WS now run
 *   6. on_bclk_ready()              the CS35L41 PLL can lock from here on
 *   7. ADM DEVICE_OPEN_V5           NULL_COPP_TOPOLOGY, endpoint 0x9020, 4 ch
 *   8. ASM OPEN_WRITE_V3            session 1 / stream 1, 16-bit
 *   9. ASM SHARED_MEM_MAP_REGIONS   64 KiB, `pa | (stream << 32)`
 *  10. ASM MEDIA_FMT_UPDATE_V2      PCM_V2, 4 ch, 16-bit, 48 kHz
 *  11. ADM MATRIX_MAP_V5            session 1 -> the COPP
 *  12. ASM SESSION_RUN_V2
 *  13. ASM DATA_WRITE_V2 x N        one 16 KiB period each, <= 4 in flight, each answers with
 *                                   an unsolicited WRITE_DONE_V2 event
 *  14. on_before_stop(), ASM CLOSE, SHARED_MEM_UNMAP, ADM CLOSE, DEVICE_STOP, clock enable = 0
 *
 * Every command is one request/answer through package/Audio/dsp/DaguAudioLink.cpp's
 * dagu_audio_link_send_apr() (the boot's own "apr_audio_svc" transport); the period completion
 * events come in through dagu_audio_link_write_done_count().
 *
 * D-019: "types.h" spellings only, DebugUtil v2 only, no static constructor -- every file-scope
 * object below is a zero-initialised POD. */
#include "types.h"
#include "DaguAudioTone.h"
#include "mmio/DaguMmio.h"   /* package/core/Common/mmio: the one register/cache primitive */
#include "time/DaguTime.h"   /* package/core/Common/time: the shared millisecond clock */
#include "../board/DaguAudioBoard.h"
#include "../ipc/DaguQ6Apr.h"
#include "DaguAudioLink.h"

#if defined(DAGU_AUDIO_KERNEL)

#include "debug/DebugUtil.h"
#include "soc/Qcom/pinctrl/QcomTlmm.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <mach/mach_time.h>
#include <string.h>

namespace {

/* ---------------------------------------------------------------------------------------------
 * Windows, clocks, cache
 * ------------------------------------------------------------------------------------------- */
struct Window {
    IOMemoryMap *map;
    volatile UINT8 *va;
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

VOID unmapWindow(Window *window)
{
    if (!window) return;
    if (window->map) {
        window->map->release();
        window->map = nullptr;
    }
    window->va = nullptr;
}

/* The shared raw-VA accessor is the one store; the barrier after every write is this block's
 * ordering contract and stays with the helper so no call site can forget it. */
UINT32 rd32(volatile UINT8 *base, UINT32 offset)
{
    return daguMmioVaRd32(base, offset);
}

VOID wr32(volatile UINT8 *base, UINT32 offset, UINT32 value)
{
    daguMmioVaWr32(base, offset, value);
    daguMmioBarrierFull();
}

UINT32 nowMs(VOID)
{
    return daguMs();
}

/* The DMA buffer is a normal cacheable allocation that the ADSP reads, so every period has to
 * be cleaned to the point of coherency before the WRITE_V2 that points at it goes out. */
VOID cacheClean(const VOID *p, UINTN len)
{
    if (!p || !len) return;
    UINT64 ctr = 0u;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const UINTN line = (UINTN)4u << ((ctr >> 16) & 15u);
    UINTPTR at = reinterpret_cast<UINTPTR>(p) & ~(line - 1u);
    const UINTPTR end = reinterpret_cast<UINTPTR>(p) + len;
    __asm__ volatile("dsb sy" ::: "memory");
    for (; at < end; at += line) {
        __asm__ volatile("dc cvac, %0" ::"r"(at) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

/* ---------------------------------------------------------------------------------------------
 * State (all zero-initialised: no static constructor)
 * ------------------------------------------------------------------------------------------- */
DaguAudioToneResult gLast = {};
volatile UINT32 gToneBusy = 0u;
volatile UINT32 gTokenSeq = 0u;
Window gTlmm = {};

/* APR tokens of this engine start well above the probe's pingCount sequence and above
 * DaguAudioLink's own synchronous range, so a concurrent `audio.ping` can never have its reply
 * stolen by a tone transaction (the link matches by token). */
constexpr UINT32 kTokenBase = 0x20000u;
constexpr UINT32 kCmdTimeoutMs = 1000u;
constexpr UINT32 kWriteTimeoutMs = 500u;
constexpr UINT32 kDrainMs = 400u;
constexpr UINT32 kPinWindowBytes = 5u * 0x1000u; /* GPIO 133..137 inclusive */
constexpr UINT32 kDriveEightMa = 3u;            /* kona TLMM drive code: mA / 2 - 1 */
constexpr UINT32 kStatusTransport = 0xFFFFFFFFu; /* a stage the transport never answered */
constexpr UINT32 kStatusForeign = 0xFFFFFFFEu;   /* answered, but not with what we asked for */

UINT32 nextToken(VOID)
{
    return kTokenBase + __atomic_add_fetch(&gTokenSeq, 1u, __ATOMIC_RELAXED);
}

/* ---------------------------------------------------------------------------------------------
 * TLMM: the four pads of the tertiary TDM (fdt.dts + pinctrl-kona.c, verified)
 *
 *   133 WEST func 1 mi2s2_sck    134 WEST func 1 mi2s2_data0
 *   135 WEST func 1 mi2s2_ws     137 WEST func 3 mi2s2_data1   <-- func 3, not 1
 *
 * All four are pull-none, 8 mA. The function index is the slot in pinctrl-kona.c's PINGROUP
 * funcs[] array (0 = gpio, f1 = 1, f2 = 2, f3 = 3), which is exactly the value TLMM_CTL bits
 * 5:2 take. OE is set on all four: the AFE drives every one of them (sck/ws always, both data
 * lines carry the TDM payload), and leaving OE to whatever the boot loader left is how a port
 * that "starts" produces no edges. */
struct TonePin {
    UINT32 gpio;
    UINT32 func;
    UINT32 pull;
    UINT32 drive;
};

const TonePin kPins[4] = {
    {133u, 1u, QCOM_TLMM_PULL_NONE, kDriveEightMa},
    {134u, 1u, QCOM_TLMM_PULL_NONE, kDriveEightMa},
    {135u, 1u, QCOM_TLMM_PULL_NONE, kDriveEightMa},
    {137u, 3u, QCOM_TLMM_PULL_NONE, kDriveEightMa},
};

INT32 setupPins(VOID)
{
    const UINT32 first = kPins[0].gpio;
    if (!mapWindow(&gTlmm, qcomTlmmPinBase(QCOM_TLMM_WEST, first), kPinWindowBytes)) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "tone: TLMM WEST window 0x%llx map failed\n",
                  (unsigned long long)qcomTlmmPinBase(QCOM_TLMM_WEST, first));
        return DaguAudioTonePins;
    }
    for (UINT32 i = 0; i < 4u; ++i) {
        const UINT32 offset = (kPins[i].gpio - first) * QCOM_TLMM_STRIDE;
        const UINT32 ctl = qcomTlmmEncodeCtl(kPins[i].func, kPins[i].pull, kPins[i].drive, true);
        wr32(gTlmm.va, offset, ctl);
        const UINT32 got = rd32(gTlmm.va, offset);
        LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "tone: gpio %u func=%u ctl=0x%x read=0x%x\n",
                  (unsigned)kPins[i].gpio, (unsigned)kPins[i].func, (unsigned)ctl,
                  (unsigned)got);
        if (((got ^ ctl) & (QCOM_TLMM_CFG_FUNC_MASK | QCOM_TLMM_CFG_DRV_MASK |
                            QCOM_TLMM_CFG_PULL_MASK)) != 0u) {
            LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "tone: gpio %u readback 0x%x != 0x%x\n",
                      (unsigned)kPins[i].gpio, (unsigned)got, (unsigned)ctl);
            return DaguAudioTonePins;
        }
    }
    return DaguAudioToneOk;
}

/* ---------------------------------------------------------------------------------------------
 * APR helpers
 * ------------------------------------------------------------------------------------------- */

/* One command, one answer. For a basic response the APR status is reported; for a real
 * response the payload is copied into rsp for the caller to decode (ADM OPEN, ASM MEM_MAP). */
INT32 command(UINT32 token, const UINT8 *packet, UINT32 length, UINT32 expectedOpcode,
              UINT32 *stageStatus, UINT8 *rsp, UINTN rspCap, UINTN *rspLen)
{
    UINT32 opcode = 0u;
    UINT32 status = 0u;
    UINTN copied = 0u;
    const INT32 rc = dagu_audio_link_send_apr(packet, length, token, kCmdTimeoutMs, &opcode,
                                              &status, rsp, rspCap, &copied);
    if (rc != DaguAudioLinkOk) {
        if (stageStatus) *stageStatus = kStatusTransport;
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "tone: token=%u len=%u rc=%d (link)\n", (unsigned)token,
                 (unsigned)length, (int)rc);
        return DaguAudioToneLinkError;
    }
    if (rspLen) *rspLen = copied;
    if (opcode == DAGU_APR_BASIC_RSP_RESULT) {
        if (stageStatus) *stageStatus = status;
        if (status != 0u) {
            LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "tone: token=%u rejected status=%d\n", (unsigned)token,
                     (int)status);
            return DaguAudioToneAdspError;
        }
        return DaguAudioToneOk;
    }
    if (expectedOpcode != 0u && opcode != expectedOpcode) {
        if (stageStatus) *stageStatus = kStatusForeign;
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "tone: token=%u answered opcode=0x%x, wanted 0x%x\n",
                 (unsigned)token, (unsigned)opcode, (unsigned)expectedOpcode);
        return DaguAudioToneLinkError;
    }
    if (stageStatus) *stageStatus = 0u;
    return DaguAudioToneOk;
}

INT32 commandBasic(UINT32 token, const UINT8 *packet, UINT32 length, UINT32 *stageStatus)
{
    return command(token, packet, length, 0u, stageStatus, nullptr, 0u, nullptr);
}

/* Builds a DaguAprMsg view over a reply payload so the shared decoders apply unchanged. */
VOID replyView(UINT32 opcode, const UINT8 *payload, UINTN length, DaguAprMsg *msg)
{
    if (!msg) return;
    *msg = {};
    msg->opcode = opcode;
    msg->payload = payload;
    msg->payload_size = (UINT32)length;
}

BOOL waitWriteDone(UINT32 baseline, UINT32 want, UINT32 timeout_ms)
{
    const UINT32 start = nowMs();
    for (;;) {
        if ((UINT32)(dagu_audio_link_write_done_count() - baseline) >= want) return true;
        if ((UINT32)(nowMs() - start) >= timeout_ms) return false;
        (VOID)dagu_audio_link_pump();
        IOSleep(2);
    }
}

/* ---------------------------------------------------------------------------------------------
 * The engine
 * ------------------------------------------------------------------------------------------- */
struct ToneHooks {
    INT32 (*bclkReady)(VOID *context);
    VOID (*beforeStop)(VOID *context);
    VOID *context;
};

INT32 playInternal(const DaguAudioToneParams *in, const ToneHooks *hooks, DaguAudioToneResult *out)
{
    if (__atomic_exchange_n(&gToneBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        if (out) *out = gLast;
        return DaguAudioToneBusy;
    }

    DaguAudioToneParams params = {};
    DaguAudioToneResult res = {};
    if (in) {
        params = *in;
    } else {
        dagu_audio_tone_default_params(&params);
    }
    if (params.freq_hz == 0u) params.freq_hz = DAGU_AUDIO_TONE_DEFAULT_FREQ_HZ;
    if (params.duration_ms == 0u) params.duration_ms = DAGU_AUDIO_TONE_DEFAULT_MS;
    if (params.peak == 0u) params.peak = DAGU_AUDIO_TONE_DEFAULT_PEAK;
    if (params.peak > 16384u) params.peak = 16384u;
    if (params.channel_mask == 0u) params.channel_mask = DAGU_AUDIO_TONE_ALL_CHANNELS;
    if (params.channel_mask > DAGU_AUDIO_TONE_ALL_CHANNELS) {
        params.channel_mask &= DAGU_AUDIO_TONE_ALL_CHANNELS;
    }

    const UINT32 startMs = nowMs();
    INT32 rc = DaguAudioToneOk;

    IOBufferMemoryDescriptor *pcm = nullptr;
    UINT8 *pcmVa = nullptr;
    UINT64 pcmPa = 0u;
    UINT64 dspAddr = 0u;
    UINT32 memHandle = 0u;
    UINT32 coppId = 0u;
    UINT32 phase = 0u;
    BOOL afeStarted = false;
    BOOL admOpened = false;
    BOOL asmOpened = false;
    BOOL memMapped = false;
    BOOL ampUp = false;
    UINT8 pkt[128];
    UINT8 rsp[128];

    if (params.freq_hz > (DAGU_AUDIO_TONE_SAMPLE_RATE / 2u) || params.duration_ms > DAGU_AUDIO_TONE_MAX_MS) {
        res.rc = DaguAudioToneArgument;
        res.stage = DaguAudioToneStageIdle; /* never started */
        __atomic_store_n(&gToneBusy, 0u, __ATOMIC_RELEASE);
        if (out) *out = res;
        gLast = res;
        return res.rc;
    }
    if (!dagu_audio_link_open()) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "tone: APR link is not open (audio.boot first)\n");
        res.rc = DaguAudioToneNotOpen;
        res.stage = DaguAudioToneStageIdle; /* never started */
        __atomic_store_n(&gToneBusy, 0u, __ATOMIC_RELEASE);
        if (out) *out = res;
        gLast = res;
        return res.rc;
    }

    /* One physically-contiguous 64 KiB block strictly below 4 GiB: the ADSP's DMA sees these
     * pages through the bypassed apps-SMMU, and the 36-bit stream address in MEM_MAP/WRITE_V2
     * is `pa | (1 << 32)` (q6asm-dai / msm-audio-ion put the stream index in the high word).
     * The mask must therefore stop at bit 31: dagu now has 6 GiB of RAM, and the old
     * 0xFFFFFFF000ULL mask returned pa=0x1e602f000, whose bit 32 collides with that stream tag.
     * 0xFFFFF000ULL is the same 4 KiB-aligned 32-bit window J716fAdspProbe.cpp:1531 uses; the
     * span check below rejects any descriptor that still crosses 4 GiB. */
    pcm = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        (IOOptionBits)(kIODirectionInOut) | (IOOptionBits)kIOMemoryPhysicallyContiguous,
        (IOByteCount)DAGU_AUDIO_TONE_DMA_BYTES, 0xFFFFF000ULL);
    if (!pcm || pcm->prepare() != kIOReturnSuccess) {
        if (pcm) pcm->release();
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "tone: %u-byte contiguous DMA buffer unavailable\n",
                  (unsigned)DAGU_AUDIO_TONE_DMA_BYTES);
        res.rc = DaguAudioToneNoMemory;
        res.stage = DaguAudioToneStageIdle; /* never started */
        __atomic_store_n(&gToneBusy, 0u, __ATOMIC_RELEASE);
        if (out) *out = res;
        gLast = res;
        return res.rc;
    }
    {
        addr64_t segment = 0u;
        pcmPa = pcm->getPhysicalSegment(0, &segment);
        pcmVa = static_cast<UINT8 *>(pcm->getBytesNoCopy());
    }
    if (!pcmVa || pcmPa == 0u || (pcmPa + DAGU_AUDIO_TONE_DMA_BYTES) > 0x100000000ULL) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP,
                  "tone: DMA buffer unusable pa=0x%llx va=%p span=%u\n",
                  (unsigned long long)pcmPa, pcmVa, (unsigned)DAGU_AUDIO_TONE_DMA_BYTES);
        pcm->release();
        res.rc = DaguAudioToneNoMemory;
        res.stage = DaguAudioToneStageIdle; /* never started */
        __atomic_store_n(&gToneBusy, 0u, __ATOMIC_RELEASE);
        if (out) *out = res;
        gLast = res;
        return res.rc;
    }
    memset(pcmVa, 0, DAGU_AUDIO_TONE_DMA_BYTES);
    cacheClean(pcmVa, DAGU_AUDIO_TONE_DMA_BYTES);
    dspAddr = pcmPa | ((UINT64)DAGU_AUDIO_TONE_DSP_STREAM << DAGU_AUDIO_TONE_DSP_SID_SHIFT);
    res.dma_pa = dspAddr;

    LOG_INFO(TAG_AUDIO, AUDIO_ADSP,
             "tone: %u Hz %u ms mask=0x%x peak=%u pa=0x%llx bclk=%u\n", (unsigned)params.freq_hz,
             (unsigned)params.duration_ms, (unsigned)params.channel_mask, (unsigned)params.peak,
             (unsigned long long)dspAddr, (unsigned)DAGU_AUDIO_TONE_BCLK_HZ);

    do {
        /* ---- 1. the four TDM pads ---- */
        res.stage = DaguAudioToneStagePins;
        rc = setupPins();
        if (rc != DaguAudioToneOk) break;

        /* ---- 2. the 6.144 MHz TDM bit clock (0x204) ---- */
        res.stage = DaguAudioToneStageClock;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6afe_build_clock_set(
                pkt, (UINT32)sizeof pkt, token, DAGU_AUDIO_TONE_CLK_ID, DAGU_AUDIO_TONE_BCLK_HZ,
                1u);
            if (length == 0u) {
                rc = DaguAudioToneArgument;
                break;
            }
            rc = commandBasic(token, pkt, length, &res.afe_clk_st);
            if (rc != DaguAudioToneOk) break;
        }

        /* ---- 3. the TDM frame: 4 channels, 4 slots, 32-bit slots, 16-bit samples ---- */
        res.stage = DaguAudioToneStageTdm;
        {
            DaguAfeTdmCfg tdm;
            dagu_afe_tdm_default(DAGU_AUDIO_TONE_CHANNELS, DAGU_AFE_TDM_SLOT_MASK_ALL, &tdm);
            tdm.slot_width = DAGU_AUDIO_TONE_SLOT_WIDTH;
            tdm.bit_width = DAGU_AUDIO_TONE_BITS;
            tdm.ctrl_invert_sync_pulse =
                params.invert_sync ? (UINT16)DAGU_AFE_TDM_SYNC_INVERT
                                   : (UINT16)DAGU_AFE_TDM_SYNC_NORMAL;
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6afe_build_tdm_config(
                pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_TONE_PORT, &tdm);
            if (length == 0u) {
                rc = DaguAudioToneArgument;
                break;
            }
            rc = commandBasic(token, pkt, length, &res.afe_tdm_st);
            if (rc != DaguAudioToneOk) break;
        }

        /* ---- 4. slot mapping: byte offsets {0,4,8,12}, 16-bit samples, MSB aligned ---- */
        res.stage = DaguAudioToneStageSlots;
        {
            const UINT16 offsets[DAGU_AUDIO_TONE_CHANNELS] = {
                0u, (UINT16)DAGU_AFE_TDM_SLOT_BYTES, (UINT16)(2u * DAGU_AFE_TDM_SLOT_BYTES),
                (UINT16)(3u * DAGU_AFE_TDM_SLOT_BYTES)};
            DaguAfeSlotMap map;
            dagu_afe_slot_map_default((UINT16)DAGU_AUDIO_TONE_CHANNELS, (UINT16)DAGU_AUDIO_TONE_BITS,
                                      offsets, &map);
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6afe_build_slot_mapping(
                pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_TONE_PORT, &map);
            if (length == 0u) {
                rc = DaguAudioToneArgument;
                break;
            }
            rc = commandBasic(token, pkt, length, &res.afe_slot_st);
            if (rc != DaguAudioToneOk) break;
        }

        /* ---- 5. DEVICE_START: from here BCLK and WS are on the pads ---- */
        res.stage = DaguAudioToneStageStart;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6afe_build_device_start(
                pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_TONE_PORT, 1u);
            if (length == 0u) {
                rc = DaguAudioToneArgument;
                break;
            }
            rc = commandBasic(token, pkt, length, &res.afe_start_st);
            if (rc != DaguAudioToneOk) break;
            afeStarted = true;
        }

        /* ---- 6. the amplifier may lock its PLL now ---- */
        res.stage = DaguAudioToneStageAmp;
        if (hooks && hooks->bclkReady) {
            ampUp = true;
            const INT32 ampRc = hooks->bclkReady(hooks->context);
            if (ampRc != 0) {
                LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "tone: amplifier bring-up rc=%d; stopping\n",
                          (int)ampRc);
                rc = DaguAudioToneAmpFailed;
                break;
            }
        }

        /* ---- 7. ADM: a playback COPP on the TDM endpoint ---- */
        res.stage = DaguAudioToneStageAdmOpen;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6adm_build_open_v5(
                pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_TONE_PORT,
                (UINT16)DAGU_ADM_COPP_OPEN_RX, (UINT16)DAGU_AUDIO_TONE_CHANNELS,
                (UINT16)DAGU_AUDIO_TONE_BITS, DAGU_AUDIO_TONE_SAMPLE_RATE);
            if (length == 0u) {
                rc = DaguAudioToneArgument;
                break;
            }
            UINTN rspLen = 0u;
            rc = command(token, pkt, length, DAGU_ADM_CMDRSP_DEVICE_OPEN_V5, nullptr, rsp,
                         (UINTN)sizeof rsp, &rspLen);
            if (rc != DaguAudioToneOk) break;
            DaguAprMsg msg = {};
            DaguAprAdmOpenRsp openRsp = {};
            replyView(DAGU_ADM_CMDRSP_DEVICE_OPEN_V5, rsp, rspLen, &msg);
            if (dagu_apr_decode_adm_open_rsp(&msg, &openRsp) != 0) {
                rc = DaguAudioToneLinkError;
                break;
            }
            res.adm_open_st = openRsp.status;
            if (openRsp.status != 0u) {
                LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "tone: ADM open status=%d\n",
                          (int)openRsp.status);
                rc = DaguAudioToneAdspError;
                break;
            }
            coppId = openRsp.copp_id;
            admOpened = true;
            LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "tone: copp=0x%x\n", (unsigned)coppId);
        }

        /* ---- 8. ASM: session 1 / stream 1, 16-bit ---- */
        res.stage = DaguAudioToneStageAsmOpen;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6asm_build_open_write_v3(
                pkt, (UINT32)sizeof pkt, token, 1u, 1u, (UINT16)DAGU_AUDIO_TONE_BITS);
            if (length == 0u) {
                rc = DaguAudioToneArgument;
                break;
            }
            rc = commandBasic(token, pkt, length, &res.asm_open_st);
            if (rc != DaguAudioToneOk) break;
            asmOpened = true;
        }

        /* ---- 9. map the 64 KiB buffer (36-bit DSP address) ---- */
        res.stage = DaguAudioToneStageMemMap;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6asm_build_mem_map(
                pkt, (UINT32)sizeof pkt, token, dspAddr, DAGU_AUDIO_TONE_DMA_BYTES);
            if (length == 0u) {
                rc = DaguAudioToneArgument;
                break;
            }
            UINTN rspLen = 0u;
            rc = command(token, pkt, length, DAGU_ASM_CMDRSP_SHARED_MEM_MAP, &res.asm_mmap_st,
                         rsp, (UINTN)sizeof rsp, &rspLen);
            if (rc != DaguAudioToneOk) break;
            DaguAprMsg msg = {};
            DaguAprAsmMapRsp mapRsp = {};
            replyView(DAGU_ASM_CMDRSP_SHARED_MEM_MAP, rsp, rspLen, &msg);
            if (dagu_apr_decode_asm_map_rsp(&msg, &mapRsp) != 0 || mapRsp.mem_map_handle == 0u) {
                LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "tone: MEM_MAP gave no handle\n");
                res.asm_mmap_st = 1u;
                rc = DaguAudioToneNoDma;
                break;
            }
            memHandle = mapRsp.mem_map_handle;
            memMapped = true;
            res.mem_handle = memHandle;
            LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "tone: mem_map_handle=0x%x\n", (unsigned)memHandle);
        }

        /* ---- 10. the stream format the ADSP must expect ---- */
        res.stage = DaguAudioToneStageFormat;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6asm_build_media_fmt_pcm_v2(
                pkt, (UINT32)sizeof pkt, token, 1u, 1u, (UINT16)DAGU_AUDIO_TONE_CHANNELS,
                (UINT16)DAGU_AUDIO_TONE_BITS, DAGU_AUDIO_TONE_SAMPLE_RATE);
            if (length == 0u) {
                rc = DaguAudioToneArgument;
                break;
            }
            rc = commandBasic(token, pkt, length, &res.asm_fmt_st);
            if (rc != DaguAudioToneOk) break;
        }

        /* ---- 11. route the session into the COPP ---- */
        res.stage = DaguAudioToneStageMap;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6adm_build_matrix_map_v5(
                pkt, (UINT32)sizeof pkt, token, DAGU_ADM_MATRIX_AUDIO_RX, 1u, (UINT16)coppId);
            if (length == 0u) {
                rc = DaguAudioToneArgument;
                break;
            }
            rc = commandBasic(token, pkt, length, &res.adm_map_st);
            if (rc != DaguAudioToneOk) break;
        }

        /* ---- 12. run ---- */
        res.stage = DaguAudioToneStageRun;
        {
            const UINT32 token = nextToken();
            const UINT32 length = dagu_q6asm_build_run_v2(pkt, (UINT32)sizeof pkt, token, 1u, 1u);
            if (length == 0u) {
                rc = DaguAudioToneArgument;
                break;
            }
            rc = commandBasic(token, pkt, length, &res.asm_run_st);
            if (rc != DaguAudioToneOk) break;
        }

        /* ---- 13. the tone itself: one 16 KiB period at a time, four in flight ---- */
        res.stage = DaguAudioToneStageWrite;
        {
            const UINT32 baseline = dagu_audio_link_write_done_count();
            const UINT32 playStart = nowMs();
            UINT32 sent = 0u;
            while ((UINT32)(nowMs() - playStart) < params.duration_ms) {
                if (sent >= DAGU_AUDIO_TONE_PERIODS) {
                    if (!waitWriteDone(baseline, sent - (DAGU_AUDIO_TONE_PERIODS - 1u),
                                       kWriteTimeoutMs)) {
                        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP,
                                  "tone: no WRITE_DONE after %u buffers\n", (unsigned)sent);
                        rc = DaguAudioToneNoDma;
                        break;
                    }
                }
                const UINT32 offset =
                    (sent % DAGU_AUDIO_TONE_PERIODS) * DAGU_AUDIO_TONE_PERIOD_BYTES;
                dagu_audio_gen_tone_tdm_s16le(
                    reinterpret_cast<INT16 *>(pcmVa + offset), DAGU_AUDIO_TONE_PERIOD_FRAMES,
                    DAGU_AUDIO_TONE_SAMPLE_RATE, params.freq_hz, params.channel_mask,
                    (INT16)params.peak, &phase);
                cacheClean(pcmVa + offset, DAGU_AUDIO_TONE_PERIOD_BYTES);

                const UINT32 token = nextToken();
                const UINT32 length = dagu_q6asm_build_write_v2(
                    pkt, (UINT32)sizeof pkt, token, 1u, 1u, dspAddr + offset, memHandle,
                    DAGU_AUDIO_TONE_PERIOD_BYTES, sent + 1u);
                if (length == 0u) {
                    rc = DaguAudioToneArgument;
                    break;
                }
                if (dagu_audio_link_send_raw(pkt, length, kWriteTimeoutMs) != DaguAudioLinkOk) {
                    LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "tone: WRITE_V2 seq=%u not queued\n",
                              (unsigned)(sent + 1u));
                    rc = DaguAudioToneLinkError;
                    break;
                }
                ++sent;
                res.writes_sent = sent;
            }
            /* Let the queued periods finish before the amplifier is powered down, so the last
             * buffer is never truncated into a click. */
            if (sent != 0u) (VOID)waitWriteDone(baseline, sent, kDrainMs);
            res.writes_done = dagu_audio_link_write_done_count() - baseline;
            if (rc == DaguAudioToneOk && sent == 0u) rc = DaguAudioToneNoDma;
        }

        /* Reached only when every stage above succeeded; a failed stage keeps its own number
         * so the negated value the caller sees names the command that stopped. */
        if (rc == DaguAudioToneOk) res.stage = DaguAudioToneStageTeardown;
    } while (0);

    /* ---- 14. teardown, always in the reverse order of setup ---- */
    if (ampUp && hooks && hooks->beforeStop) hooks->beforeStop(hooks->context);

    if (asmOpened) {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6asm_build_close(pkt, (UINT32)sizeof pkt, token, 1u, 1u);
        if (length != 0u) (VOID)commandBasic(token, pkt, length, nullptr);
    }
    if (memMapped) {
        const UINT32 token = nextToken();
        const UINT32 length =
            dagu_q6asm_build_mem_unmap(pkt, (UINT32)sizeof pkt, token, memHandle);
        if (length != 0u) (VOID)commandBasic(token, pkt, length, nullptr);
    }
    if (admOpened) {
        const UINT32 token = nextToken();
        const UINT32 length = dagu_q6adm_build_close_v5(
            pkt, (UINT32)sizeof pkt, token, (UINT16)DAGU_AUDIO_TONE_PORT, (UINT16)coppId);
        if (length != 0u) (VOID)commandBasic(token, pkt, length, nullptr);
    }
    if (afeStarted) {
        const UINT32 stopToken = nextToken();
        const UINT32 stopLength = dagu_q6afe_build_device_start(
            pkt, (UINT32)sizeof pkt, stopToken, (UINT16)DAGU_AUDIO_TONE_PORT, 0u);
        if (stopLength != 0u) (VOID)commandBasic(stopToken, pkt, stopLength, nullptr);

        const UINT32 clkToken = nextToken();
        const UINT32 clkLength = dagu_q6afe_build_clock_set(
            pkt, (UINT32)sizeof pkt, clkToken, DAGU_AUDIO_TONE_CLK_ID, 0u, 0u);
        if (clkLength != 0u) (VOID)commandBasic(clkToken, pkt, clkLength, nullptr);
    }
    unmapWindow(&gTlmm);
    if (pcm) {
        pcm->complete();
        pcm->release();
    }

    res.rc = rc;
    if (rc != DaguAudioToneOk && res.stage > 0) res.stage = -res.stage;
    res.elapsed_ms = nowMs() - startMs;
    gLast = res;
    if (rc == DaguAudioToneOk) {
        res.stage = DaguAudioToneStageDone;
        gLast = res;
        LOG_INFO(TAG_AUDIO, AUDIO_ADSP,
                 "tone: ok %u Hz %u ms ch=0x%x writes=%u/%u copp=0x%x mem=0x%x %u ms\n",
                 (unsigned)params.freq_hz, (unsigned)params.duration_ms,
                 (unsigned)params.channel_mask, (unsigned)res.writes_sent,
                 (unsigned)res.writes_done, (unsigned)coppId, (unsigned)memHandle,
                 (unsigned)res.elapsed_ms);
    } else {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "tone: rc=%d stage=%d %u ms (clk=%d tdm=%d slot=%d "
                 "start=%d adm=%d map=%d asm=%d mmap=%d fmt=%d run=%d)\n",
                 (int)res.rc, (int)res.stage, (unsigned)res.elapsed_ms, (int)res.afe_clk_st,
                 (int)res.afe_tdm_st, (int)res.afe_slot_st, (int)res.afe_start_st,
                 (int)res.adm_open_st, (int)res.adm_map_st, (int)res.asm_open_st,
                 (int)res.asm_mmap_st, (int)res.asm_fmt_st, (int)res.asm_run_st);
    }

    __atomic_store_n(&gToneBusy, 0u, __ATOMIC_RELEASE);
    if (out) *out = res;
    return rc;
}

} /* namespace */

/* ---------------------------------------------------------------------------------------------
 * Public entry points
 * ------------------------------------------------------------------------------------------- */
VOID dagu_audio_tone_default_params(DaguAudioToneParams *out)
{
    if (!out) return;
    out->freq_hz = DAGU_AUDIO_TONE_DEFAULT_FREQ_HZ;
    out->duration_ms = DAGU_AUDIO_TONE_DEFAULT_MS;
    out->channel_mask = DAGU_AUDIO_TONE_ALL_CHANNELS;
    out->peak = DAGU_AUDIO_TONE_DEFAULT_PEAK;
    out->invert_sync = true;
}

INT32 dagu_audio_tone_play(const DaguAudioToneParams *params, DaguAudioToneResult *out)
{
    return playInternal(params, nullptr, out);
}

INT32 dagu_audio_tone_play_with_amp(const DaguAudioToneParams *params,
                                    INT32 (*on_bclk_ready)(VOID *context),
                                    VOID (*on_before_stop)(VOID *context), VOID *context,
                                    DaguAudioToneResult *out)
{
    ToneHooks hooks = {on_bclk_ready, on_before_stop, context};
    return playInternal(params, &hooks, out);
}

const DaguAudioToneResult *dagu_audio_tone_last_result(VOID)
{
    return &gLast;
}

#endif /* DAGU_AUDIO_KERNEL */

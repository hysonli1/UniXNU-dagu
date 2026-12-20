/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* `audio.*` console family for the dagu USB-CDC debug console (M2 Audio Phase A/B/C/D/E).
 *
 * The dispatcher in package/UsbDagu/DaguUsbCdc.cpp calls this next to
 * dagu_sensors_handle_command(), through a weak import, so a kernel built without
 * package/Audio still answers every command it already owned. This file owns no hardware and
 * no thread of its own: read-only forms print the cached survey, the `run` forms ask the probe
 * in package/Audio/kernel for another snapshot, and `audio.tone` drives the Phase C engine
 * (package/Audio/dsp/DaguAudioTone.cpp) and the amplifier power state synchronously on the
 * calling (USB) thread.
 *
 * Commands:
 *   audio.survey          the cached ADSP read-only survey
 *   audio.survey run      re-run the read-only survey, then print it
 *   audio.amp             the cached GENI bus diagnosis and the four CS35L41 ids
 *   audio.amp probe       re-run the amplifier probe with the active-high reset pulse
 *   audio.amp nopulse     re-run it reading DEVID/REVID without touching the reset lines
 *   audio.amp regs        read the four chips' live PWR/IRQ/PLL/FORMAT/VOL registers
 *   audio.amp off         force all four amplifiers down (mute, GLOBAL_EN clear)
 *   audio.boot            Phase B: boot the ADSP, open GLINK "apr_audio_svc", probe APR
 *   audio.adsp            the cached Phase B state, refreshed against SMP2P/GLINK now
 *   audio.ping            one more read-only AFE probe on the open APR channel
 *   audio.tone [...]      Phase C: 4-slot tertiary TDM sine, amplified and unamplified forms
 *   audio.hal             Phase D: HAL mount stage/status, DaguAudio service, host clock,
 *                         the HAL's volume, and the streaming engine's counters
 *   audio.mic [...]       Phase E: the single-mic ADC capture (`audio.mic [adc] [ms]`, default
 *                         2 s of ADC0/AMIC1), `audio.mic select <0..3>`, `audio.mic status` and
 *                         `audio.mic gain [0..20]` (WCD938x analog gain, default code 12)
 *   audio.wcd [reg <hex>] Phase E: bring up `swr2` + the WCD938x and print the codec probe (or
 *                         read one codec register over the command FIFO)
 *   audio.cap [adc] [ms]  Phase E self-test of the HAL *input* path: the dual-mic hw setup,
 *                         then START_IN/STOP_IN on ASM session 2 while polling the 2ch capture
 *                         counters (legacy adc ignored, default 1000 ms)
 *   audio.help            the list above
 *
 * D-019: "types.h" types only, DebugUtil v2 only (this file formats console text, it does not
 * log), no static constructor -- the only file-scope objects are constant string tables and the
 * IOSleep declaration below (a function, not an object). */
#include "types.h"
#include "../kernel/DaguAudioProbe.h"
#include "../dsp/DaguAudioLink.h"
#include "../dsp/DaguAudioTone.h"
#include "../dsp/DaguAudioStream.h"
#include "../dsp/DaguAudioMic.h"
#include "../dsp/DaguSwrWcd.h"
#include "../amp/DaguAudioAmpProbe.h"
#include "../amp/DaguCs35l41Dsp.h"
#include "../dsp/DaguAcdb.h"

/* The kernel builds with -nostdlibinc, so the libc++ wrappers (<cstdarg>/<cstdio>) are not on
 * the include path. <stdarg.h> is the compiler's own header and the one function this file
 * needs (vsnprintf) is a libkern export; both are spelled here rather than pulled from a
 * hosted header. UINTN is the pointer-width length the ABI expects. */
#include <stdarg.h>

extern "C" int vsnprintf(CHAR8 *out, UINTN size, const CHAR8 *format, va_list args)
    __attribute__((format(printf, 3, 0)));

/* The one kernel service this file calls: IOSleep, for the `audio.cap` poll loop. libkern exports
 * it as a plain C symbol on arm64 XNU (IOLib.h declares it with no C++ linkage, and this file
 * cannot include IOKit: the host tests compile it without an SDK). */
extern "C" void IOSleep(unsigned int milliseconds);

namespace {

constexpr UINTN kTokenBytes = 24u;
constexpr UINTN kLineBytes = 208u;

BOOL strEqNoCase(const CHAR8 *left, const CHAR8 *right)
{
    if (!left || !right) return false;
    while (*left && *right) {
        CHAR8 a = *left++;
        CHAR8 b = *right++;
        if (a >= 'A' && a <= 'Z') a = (CHAR8)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (CHAR8)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return *left == 0 && *right == 0;
}

/* Copies the next whitespace-delimited token; FALSE when the cursor is exhausted. */
BOOL nextToken(const CHAR8 **cursor, CHAR8 *out, UINTN capacity)
{
    const CHAR8 *at = *cursor;
    if (!at || !out || capacity == 0u) return false;
    while (*at == ' ' || *at == '\t') ++at;
    if (!*at) {
        *cursor = at;
        return false;
    }
    UINTN used = 0u;
    while (*at && *at != ' ' && *at != '\t') {
        if (used + 1u < capacity) out[used++] = *at;
        ++at;
    }
    out[used] = 0;
    *cursor = at;
    return true;
}

/* One console line: the reply ring is all-or-nothing per write, so a line is formatted into
 * one buffer and emitted once. */
VOID emitLine(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, const CHAR8 *format, ...)
    __attribute__((format(printf, 3, 4)));

VOID emitLine(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, const CHAR8 *format, ...)
{
    CHAR8 line[kLineBytes];
    va_list args;
    va_start(args, format);
    (VOID)vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    emit(ctx, line);
}

VOID emitAmp(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, const DaguAudioAmpSurvey *amp);

/* Defined in the Phase E section below; `audio.mic status` and `audio.hal` fold it in without
 * touching hardware (it reads DaguSwrWcd's cached probe). */
VOID emitWcdLine(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx);

/* ---- survey -------------------------------------------------------------------- */

VOID emitSurvey(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx)
{
    const DaguAudioSurvey *survey = dagu_audio_last_survey();
    if (!survey || !survey->ran) {
        emit(ctx, "[audio] no survey yet: `audio.survey run` reads it now\r\n");
        return;
    }

    emitLine(emit, ctx, "[audio] survey: mask=0x%x amp=%u\r\n", (unsigned)survey->mask,
             survey->amp.probed ? 1u : 0u);
    emitLine(emit, ctx, "[audio] smem: mapped=%u mutex=%u waits=%u part=%d/0x%x\r\n",
             survey->smemMapped ? 1u : 0u, survey->mutexTaken ? 1u : 0u,
             (unsigned)survey->mutexWaits, (int)survey->partitionRc,
             (unsigned)survey->partitionSize);
    for (UINT32 index = 0; index < DAGU_AUDIO_SURVEY_ITEMS; ++index) {
        const DaguAudioSmemItem *item = &survey->item[index];
        emitLine(emit, ctx, "[audio] item %u: present=%u off=0x%x size=0x%x\r\n",
                 (unsigned)item->item, item->present ? 1u : 0u, (unsigned)item->offset,
                 (unsigned)item->size);
    }
    emitLine(emit, ctx, "[audio] pas: called=%u rc=%lld supported=0x%llx resumes=%u\r\n",
             survey->pasCalled ? 1u : 0u, (long long)survey->pasStatus,
             (unsigned long long)survey->pasSupported, (unsigned)survey->pasResumes);
    emitLine(emit, ctx, "[audio] smp2p slave-kernel: rc=%d bits=0x%x\r\n", (int)survey->smp2pRc,
             (unsigned)survey->smp2pBits);
    if (survey->crashPresent) {
        emitLine(emit, ctx, "[audio] crash(423): \"%s\" (%u B)\r\n", survey->crashText,
                 (unsigned)survey->crashSize);
    } else {
        emit(ctx, "[audio] crash(423): absent\r\n");
    }
    emitLine(emit, ctx, "[audio] qmp: rc=%d magic=0x%x ver=%u link=0x%x ch=0x%x open=%u\r\n",
             (int)survey->qmpRc, (unsigned)survey->qmpMagic, (unsigned)survey->qmpVersion,
             (unsigned)survey->qmpLinkUp, (unsigned)survey->qmpChannelUp,
             (unsigned)survey->qmpOpen);
    emitLine(emit, ctx,
             "[audio] cmd-db: rc=%d ok=%u entries=%u magic=0x%x v=%u exact=%u ready=%u\r\n",
             (int)survey->cmdDb.rc, survey->cmdDb.headerOk ? 1u : 0u,
             (unsigned)survey->cmdDb.entriesSeen, (unsigned)survey->cmdDb.magic,
             (unsigned)survey->cmdDb.version, survey->cmdDb.turboExact ? 1u : 0u,
             survey->cmdDb.ready ? 1u : 0u);
    emitLine(emit, ctx,
             "[audio] cmd-db lcx.lvl: found=%u addr=0x%x levels=%u turbo=%u@%u level=%u\r\n",
             survey->cmdDb.lcxFound ? 1u : 0u, (unsigned)survey->cmdDb.lcx.address,
             (unsigned)survey->cmdDb.lcx.levelCount, (unsigned)survey->cmdDb.turboLcxIndex,
             survey->cmdDb.turboLcx ? 1u : 0u, (unsigned)survey->cmdDb.turboLcxLevel);
    emitLine(emit, ctx,
             "[audio] cmd-db lmx.lvl: found=%u addr=0x%x levels=%u turbo=%u@%u level=%u\r\n",
             survey->cmdDb.lmxFound ? 1u : 0u, (unsigned)survey->cmdDb.lmx.address,
             (unsigned)survey->cmdDb.lmx.levelCount, (unsigned)survey->cmdDb.turboLmxIndex,
             survey->cmdDb.turboLmx ? 1u : 0u, (unsigned)survey->cmdDb.turboLmxLevel);
    if (survey->mdtFound) {
        emitLine(emit, ctx,
                 "[audio] fw: part=%s fat=%u bytes=%u pieces=%u min=0x%llx span=0x%llx "
                 "carveout=%u segs=%u/0x%llx\r\n",
                 survey->firmwarePart, survey->fatMounted ? 1u : 0u,
                 (unsigned)survey->mdtBytes, (unsigned)survey->mdtPieces,
                 (unsigned long long)survey->mdtMinPaddr,
                 (unsigned long long)survey->mdtRelocSpan, survey->carveoutOk ? 1u : 0u,
                 (unsigned)survey->segmentFiles,
                 (unsigned long long)survey->segmentBytes);
    } else {
        emitLine(emit, ctx, "[audio] fw: not read (ufs=%u fat=%u mdt=%u rc=%d)\r\n",
                 survey->ufsSymbols ? 1u : 0u, survey->fatMounted ? 1u : 0u,
                 survey->mdtFound ? 1u : 0u, (int)survey->mdtRc);
    }
    emitAmp(emit, ctx, &survey->amp);
}

/* ---- amplifiers ---------------------------------------------------------------- */

VOID emitAmp(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, const DaguAudioAmpSurvey *amp)
{
    if (!amp || !amp->probed) {
        emit(ctx, "[audio] amp: no probe yet: `audio.amp probe` reads it now\r\n");
        return;
    }
    for (UINT32 bus = 0; bus < DAGU_AUDIO_AMP_BUS_COUNT; ++bus) {
        const DaguAudioAmpBusInfo *info = &amp->bus[bus];
        emitLine(emit, ctx,
                 "[audio] bus %u: base=0x%llx prepared=%u proto_clk=0x%x fw=0x%x if_dis=0x%x "
                 "scl=0x%x\r\n",
                 (unsigned)bus, (unsigned long long)info->base, info->prepared ? 1u : 0u,
                 (unsigned)info->proto_clk, (unsigned)info->fw_rev, (unsigned)info->if_dis,
                 (unsigned)info->scl_raw);
    }
    for (UINT32 index = 0; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        const DaguCs35l41Info *chip = &amp->amp[index];
        emitLine(emit, ctx,
                 "[audio] %s: bus=%u addr=0x%02x present=%u rc=%d devid=0x%08x revid=0x%08x\r\n",
                 chip->name, (unsigned)chip->bus, (unsigned)chip->addr, chip->present ? 1u : 0u,
                 (int)chip->rc, (unsigned)chip->devid, (unsigned)chip->revid);
    }
    emitLine(emit, ctx, "[audio] amp mask: 0x%x\r\n", (unsigned)amp->present_mask);
}

/* ---- Phase B -------------------------------------------------------------------- */

/* The multi-line report `audio.boot` and `audio.adsp` share. `live` says whether the counters
 * were refreshed against the ADSP just now or are the ones the boot recorded. */
VOID emitPhaseB(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, const DaguAudioPhaseBState *st,
                BOOL live)
{
    if (!st) return;
    const DaguAdspBootState *boot = &st->boot;
    emitLine(emit, ctx, "[audio] phaseb: stage=%d rc=%d elapsed=%u ms live=%u\r\n", (int)st->stage,
             (int)st->rc, (unsigned)st->elapsedMs, live ? 1u : 0u);
    emitLine(emit, ctx,
             "[audio] boot: adsp_stage=%d rc=%d boot_ms=%u qmp=%u/%d magic=0x%x spi229=%u\r\n",
             (int)boot->stage, (int)boot->rc, (unsigned)boot->bootMs, boot->qmpOk ? 1u : 0u,
             (int)boot->qmpRc, (unsigned)boot->qmpMagic, boot->spiAttached ? 1u : 0u);
    emitLine(emit, ctx, "[audio] rpmh: ok=%u rc=%d tcs=%u lcx=%u lmx=%u votes=%u\r\n",
             boot->rpmhOk ? 1u : 0u, (int)boot->rpmhRc, (unsigned)DAGU_ADSP_RSC_TCS_INDEX,
             (unsigned)boot->lcxIndex, (unsigned)boot->lmxIndex, boot->unvoted ? 0u : 1u);
    emitLine(emit, ctx, "[audio] pas: init=%d mem=%d/0x%x auth=%d segs=%u/0x%llx\r\n",
             (int)boot->pasInitRc, (int)boot->pasMemRc, (unsigned)boot->pasMemSetupBytes,
             (int)boot->pasAuthRc, (unsigned)boot->segmentsLoaded,
             (unsigned long long)boot->segmentBytes);
    emitLine(emit, ctx, "[audio] smp2p: ready=%u handover=%u bits=0x%x polls=%u crash=%u\r\n",
             boot->smp2pReady ? 1u : 0u, boot->smp2pHandover ? 1u : 0u,
             (unsigned)boot->smp2pBits, (unsigned)boot->pollRounds,
             boot->crashPresent ? 1u : 0u);
    if (boot->crashPresent && boot->crashReason[0] != 0) {
        emitLine(emit, ctx, "[audio] crash(423): \"%s\" (%u B)\r\n", boot->crashReason,
                 (unsigned)boot->crashSize);
    }
    emitLine(emit, ctx,
             "[audio] smmu: rc=%d mapped=%u bypass=%u reused=%u foreign=%u bank=%u slot=0x%x "
             "s2cr=0x%x prot=%u\r\n",
             (int)st->smmu.rc, st->smmu.mapped ? 1u : 0u, st->smmu.bypassed ? 1u : 0u,
             st->smmu.reused ? 1u : 0u, st->smmu.foreign ? 1u : 0u, (unsigned)st->smmu.bank,
             (unsigned)st->smmu.slot, (unsigned)st->smmu.s2cr,
             (unsigned)st->smmu.protectedStreams);
    emitLine(emit, ctx,
             "[audio] glink: ver=%u local=%u remote=%u tx=%u rx=%u desc=0x%x tx_fifo=0x%x "
             "rx_fifo=0x%x open_ms=%u link_rc=%d\r\n",
             st->versionAcked ? 1u : 0u, st->aprLocalOpen ? 1u : 0u, st->aprRemoteOpen ? 1u : 0u,
             (unsigned)st->txPackets, (unsigned)st->rxPackets, (unsigned)st->txDescSize,
             (unsigned)st->txFifoSize, (unsigned)st->rxFifoSize, (unsigned)st->openMs,
             (int)st->linkRc);
    emitLine(emit, ctx,
             "[audio] apr: sent=%u count=%u alive=%u opcode=0x%x status=%d ms=%u token=%u\r\n",
             st->pingSent ? 1u : 0u, (unsigned)st->pingCount, st->pingAlive ? 1u : 0u,
             (unsigned)st->pingRspOpcode, (int)st->pingRspStatus, (unsigned)st->pingMs,
             (unsigned)st->pingToken);
}

/* ---- Phase C: `audio.tone` and the amplifier's live state ----------------------- */

/* Callback context of one tone. The engine calls on_bclk_ready right after AFE DEVICE_START,
 * when the 6.144 MHz TDM BCLK is already on the pads, so the CS35L41 PLL locks immediately;
 * on_before_stop runs after the last DMA buffer drained, which is where the chips are muted
 * and powered down (no transition lands on a running amplifier and nothing clicks). */
struct ToneAmpContext {
    UINT32 mask;
    UINT8 slots[4];
    INT32 gain_db;
    BOOL invert_fsync;
    BOOL attempted; /* the engine reached DEVICE_START and called into the amplifier */
    INT32 rc;
    DaguAudioAmpPlayState state;
};

INT32 toneAmpPowerUp(VOID *context)
{
    ToneAmpContext *amp = static_cast<ToneAmpContext *>(context);
    if (!amp) return DAGU_AUDIO_AMP_ERR_ARGS;
    amp->attempted = true;
    amp->rc = dagu_audio_amp_power_up(amp->mask, amp->slots, amp->gain_db, amp->invert_fsync,
                                      &amp->state);
    /* A chip that refused is reported line by line and the DMA still runs so the rest of the
     * path can be judged; only when nothing came up at all does the play stop here. */
    if (amp->rc != 0 && amp->state.active_mask == 0u) return amp->rc;
    return 0;
}

VOID toneAmpPowerDown(VOID *context)
{
    ToneAmpContext *amp = static_cast<ToneAmpContext *>(context);
    if (!amp) return;
    (VOID)dagu_audio_amp_power_down(amp->mask);
}

/* Unsigned decimal token, or hexadecimal with a 0x prefix (the amplifier mask). */
BOOL parseCount(const CHAR8 *text, UINT32 *out)
{
    if (!text || !*text || !out) return false;
    UINT32 base = 10u;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        base = 16u;
        text += 2;
        if (!*text) return false;
    }
    UINT32 value = 0u;
    for (; *text; ++text) {
        UINT32 digit;
        if (*text >= '0' && *text <= '9') {
            digit = (UINT32)(*text - '0');
        } else if (base == 16u && *text >= 'a' && *text <= 'f') {
            digit = (UINT32)(*text - 'a') + 10u;
        } else if (base == 16u && *text >= 'A' && *text <= 'F') {
            digit = (UINT32)(*text - 'A') + 10u;
        } else {
            return false;
        }
        if (value > (0xFFFFFFFFu - digit) / base) return false;
        value = value * base + digit;
    }
    *out = value;
    return true;
}

BOOL parseSignedCount(const CHAR8 *text, INT32 *out)
{
    if (!text || !*text || !out) return false;
    BOOL negative = false;
    if (*text == '-' || *text == '+') {
        negative = (*text == '-');
        ++text;
    }
    UINT32 magnitude = 0u;
    if (!parseCount(text, &magnitude)) return false;
    if (magnitude > 0x7FFFFFFFu) return false;
    *out = negative ? -(INT32)magnitude : (INT32)magnitude;
    return true;
}

/* Four TDM rx_slot digits in BR/BL/TL/TR order, each 0..3 (e.g. 0123, 0101, 0000). */
BOOL parseSlots(const CHAR8 *text, UINT8 slots[4])
{
    if (!text) return false;
    for (UINT32 index = 0; index < 4u; ++index) {
        if (text[index] < '0' || text[index] > '3') return false;
        slots[index] = (UINT8)(text[index] - '0');
    }
    return text[4] == 0;
}

/* The four per-chip lines `audio.tone` and `audio.amp regs` share. */
VOID emitAmpChipStates(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx,
                       const DaguAudioAmpPlayState *state)
{
    if (!state) return;
    for (UINT32 index = 0; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        const DaguAudioAmpChipState *chip = &state->chip[index];
        emitLine(emit, ctx,
                 "[audio] %s: en=%u pup=%u rc=%d slot=%u pwr=0x%08x irq1=0x%08x pll=0x%08x "
                 "fmt=0x%08x vol=0x%08x\r\n",
                 chip->name ? chip->name : "?", chip->enabled ? 1u : 0u,
                 chip->pup_done ? 1u : 0u, (int)chip->rc, (unsigned)chip->rx_slot,
                 (unsigned)chip->pwr_ctrl1, (unsigned)chip->irq1_st1, (unsigned)chip->pll_ctrl,
                 (unsigned)chip->sp_fmt, (unsigned)chip->vol_reg);
    }
}

VOID emitToneReport(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx,
                    const DaguAudioToneResult *res, const ToneAmpContext *amp)
{
    if (!res) return;
    emitLine(emit, ctx,
             "[audio] tone: rc=%d stage=%d elapsed=%u ms dma=0x%llx handle=0x%x wr=%u/%u\r\n",
             (int)res->rc, (int)res->stage, (unsigned)res->elapsed_ms,
             (unsigned long long)res->dma_pa, (unsigned)res->mem_handle,
             (unsigned)res->writes_sent, (unsigned)res->writes_done);
    emitLine(emit, ctx,
             "[audio] afe: clk=%u tdm=%u slot=%u start=%u adm: open=%u map=%u asm: open=%u "
             "mmap=%u fmt=%u run=%u\r\n",
             (unsigned)res->afe_clk_st, (unsigned)res->afe_tdm_st, (unsigned)res->afe_slot_st,
             (unsigned)res->afe_start_st, (unsigned)res->adm_open_st,
             (unsigned)res->adm_map_st, (unsigned)res->asm_open_st,
             (unsigned)res->asm_mmap_st, (unsigned)res->asm_fmt_st,
             (unsigned)res->asm_run_st);
    if (!amp) return;
    if (!amp->attempted) {
        emit(ctx, "[audio] amp: not powered (the play stopped before the BCLK-ready hook)\r\n");
        return;
    }
    emitLine(emit, ctx,
             "[audio] amp: rc=%d mask=0x%x active=0x%x gain=%d db inv=%u bclk=%u\r\n",
             (int)amp->rc, (unsigned)amp->state.requested_mask,
             (unsigned)amp->state.active_mask, (int)amp->state.gain_db,
             amp->state.invert_fsync ? 1u : 0u, (unsigned)amp->state.bclk_hz);
    emitAmpChipStates(emit, ctx, &amp->state);
}

/* `audio.tone [mask] [hz] [ms] [gain_db] [slots] [inv]`, every field optional. */
BOOL runTone(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, const CHAR8 *cursor)
{
    static const CHAR8 kUsage[] =
        "[audio] usage: audio.tone [mask] [hz] [ms] [gain_db] [slots] [inv]\r\n";
    static const CHAR8 kDefaults[] =
        "[audio] defaults: mask=0xf hz=440 ms=800 gain_db=-18 slots=0123 inv=1 "
        "(slot digits are BR BL TL TR)\r\n";

    UINT32 mask = 0xFu;
    UINT32 freq = DAGU_AUDIO_TONE_DEFAULT_FREQ_HZ;
    UINT32 durationMs = 800u;
    INT32 gainDb = -18;
    UINT8 slots[DAGU_AUDIO_AMP_COUNT] = {0u, 1u, 2u, 3u};
    UINT32 invert = 1u;

    CHAR8 token[kTokenBytes];
    UINT32 field = 0u;
    while (nextToken(&cursor, token, sizeof(token))) {
        BOOL ok = false;
        switch (field) {
        case 0u: /* amp mask: 0x1..0xf or 1..15 */
            ok = parseCount(token, &mask) && mask != 0u && mask < 16u;
            break;
        case 1u: /* 100..4000 Hz */
            ok = parseCount(token, &freq) && freq >= 100u && freq <= 4000u;
            break;
        case 2u: /* 100..5000 ms */
            ok = parseCount(token, &durationMs) && durationMs >= 100u && durationMs <= 5000u;
            break;
        case 3u: /* -60..0 dB */
            ok = parseSignedCount(token, &gainDb) && gainDb >= -60 && gainDb <= 0;
            break;
        case 4u: /* four TDM rx_slot digits */
            ok = parseSlots(token, slots);
            break;
        case 5u: /* FSYNC polarity: 0 | 1 */
            ok = parseCount(token, &invert) && invert <= 1u;
            break;
        default:
            ok = false;
            break;
        }
        if (!ok) {
            emit(ctx, "[audio] tone: bad or extra argument: ");
            emitLine(emit, ctx, "%s\r\n", token);
            emit(ctx, kUsage);
            emit(ctx, kDefaults);
            return true;
        }
        ++field;
    }

    /* Phase C needs the APR channel: boot on demand, and never start a play without it. */
    if (!dagu_audio_link_open()) {
        emit(ctx, "[audio] tone: \"apr_audio_svc\" is closed: running audio.boot first\r\n");
        DaguAudioPhaseBState phaseB = {};
        const INT32 bootRc = dagu_audio_boot_and_ping(&phaseB);
        if (bootRc != 0) {
            emitLine(emit, ctx,
                     "[audio] tone: boot failed rc=%d stage=%d ping=0x%x/%d; nothing played\r\n",
                     (int)bootRc, (int)phaseB.stage, (unsigned)phaseB.pingRspOpcode,
                     (int)phaseB.pingRspStatus);
            return true;
        }
        emitLine(emit, ctx, "[audio] tone: ADSP ready after %u ms\r\n",
                 (unsigned)phaseB.elapsedMs);
    }

    DaguAudioToneParams params = {};
    params.freq_hz = freq;
    params.duration_ms = durationMs;
    params.channel_mask = 0u;
    for (UINT32 index = 0; index < DAGU_AUDIO_AMP_COUNT; ++index) {
        if ((mask & BIT(index)) != 0u) params.channel_mask |= BIT(slots[index]);
    }
    params.peak = DAGU_AUDIO_TONE_DEFAULT_PEAK; /* 8192: the -6 dBFS ceiling, safe at -18 dB */
    params.invert_sync = (invert != 0u);

    ToneAmpContext amp = {};
    amp.mask = mask;
    amp.gain_db = gainDb;
    amp.invert_fsync = params.invert_sync;
    for (UINT32 index = 0; index < DAGU_AUDIO_AMP_COUNT; ++index) amp.slots[index] = slots[index];

    DaguAudioToneResult result = {};
    const INT32 rc = dagu_audio_tone_play_with_amp(&params, toneAmpPowerUp, toneAmpPowerDown,
                                                   &amp, &result);
    emitLine(emit, ctx,
             "[audio] tone: %u Hz %u ms ch=0x%x slots=%u%u%u%u peak=%u -> %s\r\n",
             (unsigned)freq, (unsigned)durationMs, (unsigned)params.channel_mask,
             (unsigned)slots[0], (unsigned)slots[1], (unsigned)slots[2], (unsigned)slots[3],
             (unsigned)params.peak, rc == 0 ? "played" : "failed");
    emitToneReport(emit, ctx, &result, &amp);
    return true;
}

/* ---- Phase D: `audio.hal` --------------------------------------------------------- */

/* SysHook (package/_SysHook, force-loaded) owns the mount-status table that used to be the two
 * plain C `int dagu_audio_hal_{stage,status}` globals the audio addon patch exported. One query
 * is byte-for-byte equivalent: not found (or the archive absent) leaves 0/0. */
extern "C" BOOL dagu_syshook_get_mount_status(const CHAR8 *name, INT32 *out_stage,
                                              INT32 *out_status) __attribute__((weak_import));

/* libDaguAudioHal.a (force-loaded by CONFIG_XNU_EXTRA_LD_ARCHIVES): the DaguAudio IOService the
 * AudioServerPlugIn opens. Weak for the same reason -- the console links either way. */
extern "C" BOOL dagu_audio_service_published(VOID) __attribute__((weak_import));
extern "C" UINT32 dagu_audio_service_client_opens(VOID) __attribute__((weak_import));

/* One `audio.hal` report: the boot's mount result, the service the plug-in will match, the
 * 19.2 MHz host-clock patch and the streaming engine's drain-side counters. Everything here is
 * a cached read -- it never touches hardware, so it is safe to run at any time. */
VOID emitHal(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx)
{
    INT32 stage = 0;
    INT32 status = 0;
    if (dagu_syshook_get_mount_status != nullptr) {
        (VOID)dagu_syshook_get_mount_status("audio.hal", &stage, &status);
    }
    emitLine(emit, ctx, "[audio] hal mount: stage=%d status=%d\r\n", (int)stage, (int)status);

    const BOOL published = dagu_audio_service_published ? dagu_audio_service_published() : false;
    const UINT32 opens =
        dagu_audio_service_client_opens ? dagu_audio_service_client_opens() : 0u;
    emitLine(emit, ctx, "[audio] service: published=%u opens=%u\r\n", published ? 1u : 0u,
             (unsigned)opens);

    const DaguAudioDiag *diag = dagu_audio_stream_diag();
    DaguAudioStreamStats stats = {};
    dagu_audio_stream_get_stats(&stats);

    /* host_clock_result is the kern_return_t of DAGU_AUDIO_SEL_SET_HOST_CLOCK (-1/-2 on failure),
     * host_clock is the value AudioGetHostClockFrequency() now returns. */
    emitLine(emit, ctx,
             "[audio] format: out_ch=%u in_ch=%u rate=%u period_frames=%u out_period=%uB "
             "in_period=%uB\r\n",
             (unsigned)DAGU_AUDIO_OUT_CHANNELS, (unsigned)DAGU_AUDIO_IN_CHANNELS,
             (unsigned)DAGU_AUDIO_SAMPLE_RATE, (unsigned)DAGU_AUDIO_PERIOD_FRAMES,
             (unsigned)(DAGU_AUDIO_PERIOD_FRAMES * DAGU_AUDIO_OUT_CHANNELS * 2u),
             (unsigned)(DAGU_AUDIO_PERIOD_FRAMES * DAGU_AUDIO_IN_CHANNELS * 2u));

    const UINT64 hostHz = diag ? (UINT64)diag->host_clock : stats.host_clock_hz;
    const INT32 clockRc = diag ? diag->host_clock_result : -1;
    emitLine(emit, ctx, "[audio] host_clock: kr=0x%x hz=%llu ticks_q32=0x%llx\r\n",
             (unsigned)clockRc, (unsigned long long)hostHz,
             (unsigned long long)stats.ticks_per_frame_q32);

    const UINT32 scalar = diag ? diag->volume_scalar_milli : 0u;
    const INT32 dbMilli = diag ? diag->volume_db_milli : 0;
    const UINT32 sets = diag ? diag->volume_sets : 0u;
    emitLine(emit, ctx, "[audio] volume: scalar=%u/1000 db=%dmB sets=%u\r\n",
             (unsigned)scalar, (int)dbMilli, (unsigned)sets);

    /* HAL-side property diagnostics. DaguAudioDiag records the first 32 distinct unknown
     * properties (selector + where: obj in bits 31..24, the leading scope byte in bits 7..0),
     * and DaguAudioTrace keeps the first 128 unknown (selector, object/scope/kind) pairs. Both
     * are written by the user-space plug-in into the shared control page, so printing them is
     * a plain cached read: the next device run shows exactly what VirtualAudio asked for. */
    if (diag) {
        const UINT32 unknown = diag->count;
        emitLine(emit, ctx, "[audio] hal diag: count=%u\r\n", (unsigned)unknown);
        const UINT32 shown = unknown < 8u ? unknown : 8u;
        for (UINT32 i = 0u; i < shown; ++i) {
            const UINT32 sel = diag->selector[i];
            const UINT32 where = diag->where[i];
            emitLine(emit, ctx,
                     "[audio] hal diag[%u]: obj=%u sel='%c%c%c%c' scope='%c' where=0x%08x\r\n",
                     (unsigned)i, (unsigned)(where >> 24), (char)(sel >> 24),
                     (char)(sel >> 16), (char)(sel >> 8), (char)sel, (char)(where & 0xFFu),
                     (unsigned)where);
        }
    }
    {
        const DaguAudioControl *control = dagu_audio_stream_control();
        if (control) {
            const DaguAudioTrace *trace =
                (const DaguAudioTrace *)((const UINT8 *)control + DAGU_AUDIO_TRACE_OFFSET);
            const UINT32 traced = trace->count;
            emitLine(emit, ctx, "[audio] hal trace: count=%u\r\n", (unsigned)traced);
            const UINT32 shown = traced < 8u ? traced : 8u;
            for (UINT32 i = 0u; i < shown; ++i) {
                const UINT32 sel = trace->entry[i][0];
                const UINT32 info = trace->entry[i][1];
                emitLine(emit, ctx,
                         "[audio] hal trace[%u]: obj=%u sel='%c%c%c%c' scope='%c' kind=%u "
                         "err=%u\r\n",
                         (unsigned)i, (unsigned)(info >> 24), (char)(sel >> 24),
                         (char)(sel >> 16), (char)(sel >> 8), (char)sel,
                         (char)((info >> 16) & 0xFFu), (unsigned)(info & 1u),
                         (unsigned)((info >> 1) & 1u));
            }
        }
    }

    emitLine(emit, ctx,
             "[audio] stream: init=%u active=%u starts=%u stops=%u written=%llu consumed=%llu "
             "sent=%u done=%u underruns=%u silence=%u rc=%d stage=%d\r\n",
             stats.initialized ? 1u : 0u, stats.out_active ? 1u : 0u, (unsigned)stats.start_count,
             (unsigned)stats.stop_count, (unsigned long long)stats.out_written,
             (unsigned long long)stats.out_consumed, (unsigned)stats.periods_sent,
             (unsigned)stats.periods_done, (unsigned)stats.underruns,
             (unsigned)stats.silence_periods, (int)stats.last_rc, (int)stats.last_stage);

    /* Phase E's two compact lines: the microphone hardware the WCD938x path left behind, and the
     * engine's capture-side counters. Both are cached reads, so `audio.hal` stays hardware-free
     * (a mic that was never set up simply reports ready=0). */
    DaguAudioMicHwState micHw = {};
    dagu_audio_mic_get_hw_state(&micHw);
    emitLine(emit, ctx,
             "[audio] mic_hw: ready=%u dual=%u dmic=%u adc_mask=0x%x va=0x%06x clks=0x%x\r\n",
             micHw.ready ? 1u : 0u, micHw.dual ? 1u : 0u, (unsigned)micHw.dmic_idx,
             (unsigned)micHw.adc_mask, (unsigned)micHw.va_core_id, (unsigned)micHw.clk_mask);
    {
        const INT32 gainMdb = dagu_wcd938x_adc_gain_mdb(micHw.gain_code);
        emitLine(emit, ctx, "[audio] mic_gain: code=%u (%d.%02d dB) ch0=AD4/AMIC5 ch1=AD0/AMIC1\r\n",
                 (unsigned)micHw.gain_code, (int)(gainMdb / 1000), (int)((gainMdb % 1000) / 10));
    }
    emitLine(emit, ctx,
             "[audio] capture: active=%u starts=%u stops=%u done=%u resync=%u peak=%d rc=%d "
             "stage=%d\r\n",
             stats.in_active ? 1u : 0u, (unsigned)stats.in_start_count,
             (unsigned)stats.in_stop_count, (unsigned)stats.in_periods_done,
             (unsigned)stats.in_resyncs, (int)stats.in_peak, (int)stats.in_last_rc,
             (int)stats.in_last_stage);

    /* Phase E's one-liner: whether the WCD938x came up and which ADC it is feeding. */
    emitWcdLine(emit, ctx);
}

/* ---- Phase E: `audio.mic` -------------------------------------------------------- */

/* One capture report: the rc/stage, the single ADC the samples came from and the two hardware
 * descriptors that fed it, the READ_V2 bookkeeping (completions/commands and bytes) and what the
 * PCM actually looked like -- peak, mean, nonzero and min/max. This is the whole diagnostic: a
 * silent or disconnected microphone still reads ok with nz=0 and rng=[0,0]. */
VOID emitMicCapture(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx,
                    const DaguAudioMicTestResult *res)
{
    if (!res) return;
    emitLine(emit, ctx,
             "[audio] mic: rc=%d stage=%d dmic=%u va=0x%06x clks=0x%x got=%u/%u %uB peak=%d "
             "mean=%d nz=%u rng=[%d,%d] %ums\r\n",
             (int)res->rc, (int)res->stage, (unsigned)res->dmic_idx, (unsigned)res->va_core_id,
             (unsigned)res->clk_mask, (unsigned)res->got, (unsigned)res->asked,
             (unsigned)res->bytes, (int)res->stats.peak, (int)res->stats.mean_abs,
             (unsigned)res->stats.nonzero, (int)res->stats.min_val, (int)res->stats.max_val,
             (unsigned)res->elapsed_ms);
}

VOID emitMicHw(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, const DaguAudioMicHwState *hw)
{
    const INT32 gainMdb = dagu_wcd938x_adc_gain_mdb(hw->gain_code);
    emitLine(emit, ctx,
             "[audio] mic hw: ready=%u stage=%d rc=%d dmic=%u dual=%u mask=0x%x va=0x%06x "
             "clks=0x%x votes=0x%x/0x%x\r\n",
             hw->ready ? 1u : 0u, (int)hw->stage, (int)hw->last_rc, (unsigned)hw->dmic_idx,
             hw->dual ? 1u : 0u, (unsigned)hw->adc_mask, (unsigned)hw->va_core_id,
             (unsigned)hw->clk_mask, (unsigned)hw->macro_vote_handle,
             (unsigned)hw->dcodec_vote_handle);
    emitLine(emit, ctx, "[audio] mic gain: code=%u (%d.%02d dB) ch0=AD4/AMIC5 ch1=AD0/AMIC1\r\n",
             (unsigned)hw->gain_code, (int)(gainMdb / 1000), (int)((gainMdb % 1000) / 10));
}

/* `audio.mic` (ADC0/AMIC1, 2000 ms), `audio.mic <0..3> [ms]`, `audio.mic select <0..3>`,
 * `audio.mic status` and `audio.mic gain [0..20]`. The duration is clamped by the capture itself
 * (0 = 2000, 200..5000 ms), so only the ADC index is validated here; a status/select/gain keyword
 * is matched before the positional form because none of them parses as a number. */
BOOL runMic(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, const CHAR8 *cursor)
{
    static const CHAR8 kUsage[] =
        "[audio] usage: audio.mic [adc 0..3] [ms] | audio.mic select <0..3> | audio.mic status |"
        " audio.mic gain [0..20]\r\n";

    CHAR8 token[kTokenBytes];
    BOOL haveToken = nextToken(&cursor, token, sizeof(token));

    if (haveToken) {
        if (strEqNoCase(token, "status")) {
            DaguAudioMicHwState hw = {};
            dagu_audio_mic_get_hw_state(&hw);
            emitMicHw(emit, ctx, &hw);
            emitWcdLine(emit, ctx);
            return true;
        }
        if (strEqNoCase(token, "select")) {
            UINT32 index = 0u;
            if (!nextToken(&cursor, token, sizeof(token)) || !parseCount(token, &index) ||
                index > 3u) {
                emit(ctx, kUsage);
                return true;
            }
            const INT32 selectRc = dagu_audio_mic_select_dmic(index);
            emitLine(emit, ctx, "[audio] mic select: dmic=%u rc=%d\r\n", (unsigned)index,
                     (int)selectRc);
            return true;
        }
        if (strEqNoCase(token, "gain")) {
            CHAR8 arg[kTokenBytes];
            if (!nextToken(&cursor, arg, sizeof(arg))) {
                const UINT32 cfg = dagu_audio_mic_get_gain_code();
                DaguAudioMicHwState hw = {};
                dagu_audio_mic_get_hw_state(&hw);
                const INT32 cfgMdb = dagu_wcd938x_adc_gain_mdb(cfg);
                emitLine(emit, ctx, "[audio] mic gain: cfg=%u (%d.%02d dB) hw=%u\r\n",
                         (unsigned)cfg, (int)(cfgMdb / 1000), (int)((cfgMdb % 1000) / 10),
                         (unsigned)hw.gain_code);
                return true;
            }
            UINT32 code = 0u;
            CHAR8 extra[kTokenBytes];
            if (!parseCount(arg, &code) || code > DAGU_WCD938X_ADC_GAIN_CODE_MAX ||
                nextToken(&cursor, extra, sizeof(extra))) {
                emit(ctx, kUsage);
                return true;
            }
            const INT32 setRc = dagu_audio_mic_set_gain_code(code);
            const INT32 codeMdb = dagu_wcd938x_adc_gain_mdb(code);
            emitLine(emit, ctx, "[audio] mic gain: set code=%u (%d.%02d dB) rc=%d\r\n",
                     (unsigned)code, (int)(codeMdb / 1000), (int)((codeMdb % 1000) / 10),
                     (int)setRc);
            return true;
        }
    }

    /* Positional fields: field[0] = WCD ADC index (0..3), field[1] = duration ms (default 2000). */
    UINT32 field[2] = {0u, DAGU_AUDIO_MIC_DEFAULT_MS};
    UINT32 parsed = 0u;
    while (haveToken) {
        BOOL ok;
        if (parsed == 0u) {
            ok = parseCount(token, &field[0]) && field[0] <= 3u;
        } else if (parsed == 1u) {
            ok = parseCount(token, &field[1]);
        } else {
            ok = false;
        }
        if (!ok) {
            emit(ctx, "[audio] mic: bad or extra argument: ");
            emitLine(emit, ctx, "%s\r\n", token);
            emit(ctx, kUsage);
            return true;
        }
        ++parsed;
        haveToken = nextToken(&cursor, token, sizeof(token));
    }

    DaguAudioMicTestResult result = {};
    (VOID)dagu_audio_mic_capture_test(field[0], field[1], &result);
    emitMicCapture(emit, ctx, &result);
    return true;
}

/* ---- Phase E: `audio.wcd` (DaguSwrWcd) ---------------------------------------------- */

/* Unsigned hexadecimal token, with or without the 0x prefix: `audio.wcd reg 3401` and
 * `audio.wcd reg 0x3401` both name DIGITAL_CHIP_ID0. The codec's SoundWire addresses are 16-bit,
 * so anything wider is rejected instead of silently truncated. */
BOOL parseHex(const CHAR8 *text, UINT32 *out)
{
    if (!text || !*text || !out) return false;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text += 2;
        if (!*text) return false;
    }
    UINT32 value = 0u;
    for (; *text; ++text) {
        UINT32 digit;
        if (*text >= '0' && *text <= '9') {
            digit = (UINT32)(*text - '0');
        } else if (*text >= 'a' && *text <= 'f') {
            digit = (UINT32)(*text - 'a') + 10u;
        } else if (*text >= 'A' && *text <= 'F') {
            digit = (UINT32)(*text - 'A') + 10u;
        } else {
            return false;
        }
        if (value > (0xFFFFu - digit) / 16u) return false;
        value = value * 16u + digit;
    }
    *out = value;
    return true;
}

/* The compact one-liner `audio.mic status` and `audio.hal` fold in: which codec stage is live and
 * which ADC it feeds. A cached read, so it is safe at any time (a codec that never came up simply
 * reports probed=0). */
VOID emitWcdLine(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx)
{
    DaguWcdProbeState wcd = {};
    dagu_wcd938x_get_state(&wcd);
    const INT32 gainMdb = dagu_wcd938x_adc_gain_mdb(wcd.active_gain_code);
    emitLine(emit, ctx,
             "[audio] wcd: probed=%u init=%u mic=%u rc=%d stage=%d adc=%u mask=0x%x "
             "gain=%u(%d.%02ddB) chip=%02x%02x%02x%02x\r\n",
             wcd.probed ? 1u : 0u, wcd.initialized ? 1u : 0u, wcd.mic_enabled ? 1u : 0u,
             (int)wcd.last_rc, (int)wcd.last_stage, (unsigned)wcd.active_adc,
             (unsigned)wcd.active_adc_mask, (unsigned)wcd.active_gain_code,
             (int)(gainMdb / 1000), (int)((gainMdb % 1000) / 10), wcd.chip_id[0],
             wcd.chip_id[1], wcd.chip_id[2], wcd.chip_id[3]);
}

/* One codec register for the v18c diagnostic lines. Returns 0xFF and bumps *failures when the
 * command FIFO read fails, so the value column keeps a fixed width and the caller only has to
 * report a count instead of one rc per register. */
UINT8 readCodecOr(UINT16 reg, UINT32 *failures)
{
    UINT8 value = 0u;
    if (dagu_wcd938x_reg_read(reg, &value) != 0) {
        if (failures) ++(*failures);
        return 0xFFu;
    }
    return value;
}

/* The whole probe in several lines so nothing is truncated by kLineBytes: silicon identity and
 * the GPIO 32 mux first, then the enumerated SoundWire slave and chip ID, then the frame/bank
 * state, then the raw block readbacks (the last line is what a failed probe is diagnosed from).
 * The `frame` / `codec` / `dp0` / `dp1` lines are the v18c additions: they are the only place
 * the *live* master frame word and the slave TX-hold / CDC-request registers are observable, and
 * the v18b all-zero `audio.mic` was a frame-word + TX-hold problem that no cached counter showed.
 * `setupRc` is what `audio.wcd`'s own `dagu_audio_mic_hw_setup_dual()` returned. */
VOID emitWcdReport(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, INT32 setupRc)
{
    DaguWcdProbeState wcd = {};
    dagu_wcd938x_get_state(&wcd);
    emitLine(emit, ctx, "[audio] wcd setup: rc=%d (%s)\r\n", (int)setupRc,
             setupRc == 0 ? "LPASS votes + MCLKs + swr2 + codec up" : "stopped, see stage below");
    emitLine(emit, ctx, "[audio] wcd: probed=%u init=%u mic=%u rc=%d stage=%d hw=0x%x gpio32=0x%x\r\n",
             wcd.probed ? 1u : 0u, wcd.initialized ? 1u : 0u, wcd.mic_enabled ? 1u : 0u,
             (int)wcd.last_rc, (int)wcd.last_stage, (unsigned)wcd.hw_version,
             (unsigned)wcd.gpio32_func);
    {
        const INT32 gainMdb = dagu_wcd938x_adc_gain_mdb(wcd.active_gain_code);
        emitLine(emit, ctx,
                 "[audio] wcd dev: slv=%u dev=%u id=0x%llx/0x%llx chip=%02x%02x%02x%02x "
                 "adc=%u mask=0x%x gain=%u(%d.%02ddB)\r\n",
                 wcd.slave_found ? 1u : 0u, (unsigned)wcd.dev_num,
                 (unsigned long long)wcd.slave_id_lo, (unsigned long long)wcd.slave_id_hi,
                 wcd.chip_id[0], wcd.chip_id[1], wcd.chip_id[2], wcd.chip_id[3],
                 (unsigned)wcd.active_adc, (unsigned)wcd.active_adc_mask,
                 (unsigned)wcd.active_gain_code, (int)(gainMdb / 1000),
                 (int)((gainMdb % 1000) / 10));
    }
    emitLine(emit, ctx, "[audio] wcd bus: bank=%u mcp=0x%x slv_st=0x%x irq=0x%x\r\n",
             (unsigned)wcd.active_bank, (unsigned)wcd.mcp_status, (unsigned)wcd.slv_status,
             (unsigned)wcd.irq_status);
    emitLine(emit, ctx,
             "[audio] wcd regs: comp_st=0x%x cfg=0x%x params=0x%x tx_swr=0x%x "
             "lpi=0x%x/0x%x/0x%x rst32=0x%x/0x%x\r\n",
             (unsigned)wcd.comp_status, (unsigned)wcd.comp_cfg, (unsigned)wcd.comp_params,
             (unsigned)wcd.tx_swr_ctl, (unsigned)wcd.lpi_ctl[0], (unsigned)wcd.lpi_ctl[1],
             (unsigned)wcd.lpi_ctl[2], (unsigned)wcd.rst32_ctl, (unsigned)wcd.rst32_io);

    /* v18c: what the two master banks actually hold against what they should hold. `want` is
     * dagu_swrm_frame_ctrl_active() == 0x0005000F; 0x0005010F here means the clock-divider
     * field is still set (the v18b bug). These are MMIO reads, so they work even when the codec
     * FIFO is wedged. */
    UINT32 mcp[2] = {0u, 0u};
    INT32 mcpRc[2] = {0, 0};
    mcpRc[0] = dagu_swrm_reg_read(DAGU_SWRM_MCP_FRAME_CTRL_BANK(0u), &mcp[0]);
    mcpRc[1] = dagu_swrm_reg_read(DAGU_SWRM_MCP_FRAME_CTRL_BANK(1u), &mcp[1]);
    emitLine(emit, ctx, "[audio] wcd frame: want=0x%08x mcp0=0x%08x mcp1=0x%08x rc=%d/%d\r\n",
             (unsigned)dagu_swrm_frame_ctrl_active(), (unsigned)mcp[0], (unsigned)mcp[1],
             (int)mcpRc[0], (int)mcpRc[1]);

    /* v18c: the two registers that park the TX path when they are wrong -- ANA_TX_CH2 (0x300F)
     * carries ADC1/ADC2's TX-hold bits, CDC_REQ_CTL (0x3457) arms the request engine -- plus
     * SWRS_SCP_CONTROL (0x44), whose bit 6 flags the SCP clock state. */
    UINT32 fails = 0u;
    const UINT8 txCh2 = readCodecOr(DAGU_WCD938X_ANA_TX_CH2, &fails);
    const UINT8 reqCtl = readCodecOr(DAGU_WCD938X_DIGITAL_CDC_REQ_CTL, &fails);
    const UINT8 scp = readCodecOr(DAGU_SWRS_SCP_CONTROL, &fails);
    emitLine(emit, ctx,
             "[audio] wcd codec: 300f=0x%02x 3457=0x%02x scp44=0x%02x scp_bit6=%u fails=%u\r\n",
             (unsigned)txCh2, (unsigned)reqCtl, (unsigned)scp,
             (unsigned)((scp != 0xFFu) ? ((scp >> 6) & 0x01u) : 0u), (unsigned)fails);

    /* v18c: slave DP0's whole bank pair (0x120..0x138). CHANNEL_ENABLE is the one that must be
     * non-zero while a mic runs, and the dual-bank mirror means bank1 must equal bank0. */
    const UINT8 b0Ch = readCodecOr(0x0120u, &fails);
    const UINT8 b0Sc = readCodecOr(0x0122u, &fails);
    const UINT8 b0O1 = readCodecOr(0x0124u, &fails);
    const UINT8 b0O2 = readCodecOr(0x0125u, &fails);
    const UINT8 b0Hc = readCodecOr(0x0126u, &fails);
    const UINT8 b0Ln = readCodecOr(0x0128u, &fails);
    emitLine(emit, ctx, "[audio] wcd dp0: en=0x%02x sc1=0x%02x o1=0x%02x o2=0x%02x hc=0x%02x "
                        "lane=0x%02x\r\n",
             (unsigned)b0Ch, (unsigned)b0Sc, (unsigned)b0O1, (unsigned)b0O2, (unsigned)b0Hc,
             (unsigned)b0Ln);

    const UINT8 b1Ch = readCodecOr(0x0130u, &fails);
    const UINT8 b1Sc = readCodecOr(0x0132u, &fails);
    const UINT8 b1O1 = readCodecOr(0x0134u, &fails);
    const UINT8 b1O2 = readCodecOr(0x0135u, &fails);
    const UINT8 b1Hc = readCodecOr(0x0136u, &fails);
    const UINT8 b1Ln = readCodecOr(0x0138u, &fails);
    emitLine(emit, ctx, "[audio] wcd dp1: en=0x%02x sc1=0x%02x o1=0x%02x o2=0x%02x hc=0x%02x "
                        "lane=0x%02x fails=%u\r\n",
             (unsigned)b1Ch, (unsigned)b1Sc, (unsigned)b1O1, (unsigned)b1O2, (unsigned)b1Hc,
             (unsigned)b1Ln, (unsigned)fails);

    /* Dual-mic hardware proof: slave port 1 (ADC3/ADC4, bank0/bank1) and master DP2/DP3
     * (ADC1/ADC2 and ADC3/ADC4) on both banks. Expect slv1_en 0x02/0x02, m2 0x01000101 and
     * m3 0x02000001 when the HAL pair (WCD ADC1 + ADC4) is live. */
    const UINT8 s1b0 = readCodecOr(0x0220u, &fails);
    const UINT8 s1b1 = readCodecOr(0x0230u, &fails);
    UINT32 m2[2] = {0u, 0u};
    UINT32 m3[2] = {0u, 0u};
    INT32 mRc[2] = {0, 0};
    mRc[0] |= dagu_swrm_reg_read(DAGU_SWRM_DP_PORT_CTRL_BANK(2u, 0u), &m2[0]);
    mRc[1] |= dagu_swrm_reg_read(DAGU_SWRM_DP_PORT_CTRL_BANK(2u, 1u), &m2[1]);
    mRc[0] |= dagu_swrm_reg_read(DAGU_SWRM_DP_PORT_CTRL_BANK(3u, 0u), &m3[0]);
    mRc[1] |= dagu_swrm_reg_read(DAGU_SWRM_DP_PORT_CTRL_BANK(3u, 1u), &m3[1]);
    emitLine(emit, ctx,
             "[audio] wcd dual: slv1_en=0x%02x/0x%02x m2=0x%08x/0x%08x m3=0x%08x/0x%08x "
             "rc=%d/%d fails=%u\r\n",
             (unsigned)s1b0, (unsigned)s1b1, (unsigned)m2[0], (unsigned)m2[1],
             (unsigned)m3[0], (unsigned)m3[1], (int)mRc[0], (int)mRc[1], (unsigned)fails);
}

/* `audio.wcd` brings the path up through the normal mic setup -- so the two LPASS votes, the four
 * Bolero MCLKs, `swr2` and the codec init all run in the order they require -- and then dumps the
 * probe. `audio.wcd reg <hex>` reads one codec register over the command FIFO and needs the same
 * bring-up, so a cold `audio.wcd reg 3401` still answers instead of DaguWcdNotProbed. */
BOOL runWcd(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, const CHAR8 *cursor)
{
    static const CHAR8 kUsage[] =
        "[audio] usage: audio.wcd | audio.wcd reg <hex addr> (e.g. 3401 or 0x3401)\r\n";

    CHAR8 token[kTokenBytes];
    if (!nextToken(&cursor, token, sizeof(token))) {
        emitWcdReport(emit, ctx, dagu_audio_mic_hw_setup_dual());
        return true;
    }

    if (!strEqNoCase(token, "reg")) {
        emit(ctx, kUsage);
        return true;
    }

    UINT32 reg = 0u;
    if (!nextToken(&cursor, token, sizeof(token)) || !parseHex(token, &reg)) {
        emit(ctx, kUsage);
        return true;
    }

    /* One 16-bit codec address (DIGITAL_CHIP_ID0 0x3401 .. TX_REQ_FB_CTL_4 0x34D4). */
    UINT8 value = 0u;
    const INT32 setupRc = dagu_audio_mic_hw_setup_dual();
    const INT32 rc = dagu_wcd938x_reg_read((UINT16)reg, &value);
    emitLine(emit, ctx, "[audio] wcd setup: rc=%d\r\n", (int)setupRc);
    emitLine(emit, ctx, "[audio] wcd reg 0x%04x = 0x%02x (rc=%d)\r\n", (unsigned)reg,
             (unsigned)value, (int)rc);
    return true;
}

/* ---- Phase E self-test: `audio.cap` ------------------------------------------------ */

/* Clamped here, not in the engine, so the report always prints what actually ran. */
constexpr UINT32 kCapMinMs = 100u;
constexpr UINT32 kCapMaxMs = 5000u;
constexpr UINT32 kCapDefaultMs = 1000u;
constexpr UINT32 kCapPollMs = 50u;
constexpr UINT32 kCapDrainMs = 50u;
constexpr INT32 kCapNoPeriods = -10;

/* `audio.cap [legacy adc] [ms]` -- the Phase E self-test of the *CoreAudio input path*, i.e.
 * exactly what an app recording through the HAL would exercise, without needing one:
 *
 *   dual mic hw setup (LPASS votes, MCLKs, swr2, WCD938x, DEC0+DEC1) -> DAGU_AUDIO_SEL_START_IN
 *     -> 50 ms polls of DaguAudioStreamStats -> DAGU_AUDIO_SEL_STOP_IN -> 50 ms drain
 *
 * The HAL input path is always the native 2ch pair (ch0=Top/AMIC5, ch1=Main/AMIC1); the legacy
 * optional ADC argument is accepted for old scripts but ignored. `audio.mic` proves one codec ADC
 * with its own DMA; this proves the kernel half of the HAL: ASM session 2 opened by the service
 * thread, every READ_DONE_V2 landing a 10 ms 2ch period (1920 B) in the 256 KiB ring, the ring
 * cursor advancing and the level meter moving.
 *
 * Nothing here blocks on the ADSP: dagu_audio_stream_request() only records a request and wakes the
 * service thread, and the poll loop watches counters. The only waits are IOSleep. Both metrics are
 * printed exactly as observed -- a rising period count with a zero peak means the ring is being
 * filled with silence, which is a different failure from "the session never opened" and must not
 * be read as success. */
BOOL runCap(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, const CHAR8 *cursor)
{
    static const CHAR8 kUsage[] =
        "[audio] usage: audio.cap [legacy adc 0..3, ignored] [ms 100..5000]\r\n";

    /* Positional fields: field[0] = legacy codec ADC (0..3, ignored), field[1] = ms (default 1000). */
    UINT32 adc = 0u;
    UINT32 durationMs = kCapDefaultMs;
    UINT32 parsed = 0u;
    CHAR8 token[kTokenBytes];
    while (nextToken(&cursor, token, sizeof(token))) {
        BOOL ok;
        if (parsed == 0u) {
            ok = parseCount(token, &adc) && adc <= 3u;
        } else if (parsed == 1u) {
            ok = parseCount(token, &durationMs);
        } else {
            ok = false;
        }
        if (!ok) {
            emitLine(emit, ctx, "[audio] cap: bad or extra argument: %s\r\n", token);
            emit(ctx, kUsage);
            return true;
        }
        ++parsed;
    }
    if (durationMs < kCapMinMs) durationMs = kCapMinMs;
    if (durationMs > kCapMaxMs) durationMs = kCapMaxMs;

    /* Step 1: bring up the native dual-mic pair the HAL START_IN path uses (never the legacy
     * single ADC the `audio.mic` console command may have selected). */
    const INT32 setupRc = dagu_audio_mic_hw_setup_dual();
    if (setupRc != 0) {
        emitLine(emit, ctx, "[audio] cap: dual mic hw setup failed rc=%d\r\n", (int)setupRc);
        emitWcdLine(emit, ctx);
        return true;
    }
    DaguAudioMicHwState capHw = {};
    dagu_audio_mic_get_hw_state(&capHw);
    {
        const INT32 gainMdb = dagu_wcd938x_adc_gain_mdb(capHw.gain_code);
        emitLine(emit, ctx,
                 "[audio] cap mic: dual=%u adc_mask=0x%x gain=%u(%d.%02ddB) "
                 "ch0=AD4/AMIC5 ch1=AD0/AMIC1 ch=%u\r\n",
                 capHw.dual ? 1u : 0u, (unsigned)capHw.adc_mask, (unsigned)capHw.gain_code,
                 (int)(gainMdb / 1000), (int)((gainMdb % 1000) / 10),
                 (unsigned)DAGU_AUDIO_IN_CHANNELS);
    }

    /* Step 2: the baseline. in_periods_done / in_resyncs are monotonic since boot and in_peak is
     * the loudest sample of the whole stream so far, so only the deltas below belong to this run. */
    DaguAudioStreamStats before = {};
    dagu_audio_stream_get_stats(&before);

    /* Step 3: non-blocking start of ASM session 2 (the HAL's StartIO(INPUT) equivalent). */
    const INT32 startRc = dagu_audio_stream_request(DAGU_AUDIO_SEL_START_IN);
    INT32 rc = startRc;

    /* Step 4: poll. in_active is sampled too, so the summary can say whether the service thread
     * ever opened the session, and the peak is the maximum over every sample. */
    INT32 peak = before.in_peak;
    BOOL sawActive = before.in_active;
    if (startRc == 0) {
        for (UINT32 waited = 0u; waited <= durationMs; waited += kCapPollMs) {
            DaguAudioStreamStats now = {};
            dagu_audio_stream_get_stats(&now);
            if (now.in_peak > peak) peak = now.in_peak;
            if (now.in_active) sawActive = true;
            if (waited != 0u) IOSleep(kCapPollMs);
        }
    }

    /* Step 5: stop, then let the service thread tear the session down and land the last period. */
    const INT32 stopRc = dagu_audio_stream_request(DAGU_AUDIO_SEL_STOP_IN);
    IOSleep(kCapDrainMs);

    /* Step 6: what this run produced. The deltas come from the counters, not from a flag, so a
     * second `audio.cap` still reports its own periods. */
    DaguAudioStreamStats after = {};
    dagu_audio_stream_get_stats(&after);
    if (after.in_peak > peak) peak = after.in_peak;
    if (after.in_active) sawActive = true;

    const UINT32 periods = after.in_periods_done;
    const UINT32 gained =
        (periods >= before.in_periods_done) ? (periods - before.in_periods_done) : 0u;
    const UINT32 resyncs =
        (after.in_resyncs >= before.in_resyncs) ? (after.in_resyncs - before.in_resyncs) : 0u;
    const UINT32 gainedPeak = (peak > before.in_peak) ? (UINT32)(peak - before.in_peak) : 0u;

    /* A counter that did not move is the one thing an operator must not miss, so it overrides a
     * clean request/stop pair with a non-zero rc (-10 is this command's "no capture periods"). */
    if (gained == 0u && rc == 0) rc = kCapNoPeriods;

    emitLine(emit, ctx,
             "[audio] cap: rc=%d ms=%u periods=%u(+%u) peak=%d resync=%u in_rc=%d "
             "stage=%d active=%u legacy_adc=%u\r\n",
             (int)rc, (unsigned)durationMs, (unsigned)periods, (unsigned)gained,
             (int)peak, (unsigned)resyncs, (int)after.in_last_rc, (int)after.in_last_stage,
             sawActive ? 1u : 0u, (unsigned)adc);

    /* Second line: the ring itself. `gained_peak` is this run's own loudest sample, and
     * `in_written` is control->in_written -- the capture cursor the HAL reads at -- together with
     * `to_end`, how many frames of cursor room remain before the ring's end. The engine does not
     * publish its write position as a ring distance, so the cursor and its distance to the end of
     * the 256 KiB (2ch) ring are what is printed; nothing is invented to look like a fill level. A
     * silent-but-running capture is exactly periods>0 with peak=0: it is printed that way, not as
     * success. */
    const DaguAudioControl *control = dagu_audio_stream_control();
    const UINT64 inWritten = control ? control->in_written : 0u;
    UINT32 toRingEnd = 0u;
    const BOOL cursorKnown = dagu_audio_stream_ring_distance(DAGU_AUDIO_STREAM_IN_RING_FRAMES, 0u,
                                                             inWritten, &toRingEnd);
    emitLine(emit, ctx,
             "[audio] cap ring: in_active=%u starts=%u stops=%u last_rc=%d last_stage=%d "
             "in_written=%llu%s to_end=%u%s gained_peak=%u\r\n",
             after.in_active ? 1u : 0u, (unsigned)after.in_start_count,
             (unsigned)after.in_stop_count, (int)after.in_last_rc, (int)after.in_last_stage,
             (unsigned long long)inWritten, cursorKnown ? "" : "?",
             (unsigned)(cursorKnown ? toRingEnd : 0u), cursorKnown ? "" : "?",
             (unsigned)gainedPeak);
    emitLine(emit, ctx, "[audio] cap req: start=%d stop=%d setup=%d ring_frames=%u\r\n",
             (int)startRc, (int)stopRc, (int)setupRc,
             (unsigned)DAGU_AUDIO_STREAM_IN_RING_FRAMES);
    return true;
}

/* ---- Halo DSP / ACDB console helpers -------------------------------------------- */

/* Optional decimal or 0x-prefixed hex mask, defaulting to 0xF when the token is absent. */
BOOL parseOptionalMask(const CHAR8 *text, BOOL present, UINT32 minValue, UINT32 maxValue,
                       UINT32 *out)
{
    UINT32 value = 0xFu;
    if (present && !parseCount(text, &value)) return false;
    if (value < minValue || value > maxValue) return false;
    *out = value;
    return true;
}

BOOL runAmpDsp(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, const CHAR8 *cursor)
{
    const CHAR8 *usage =
        "[audio] usage: audio.amp dsp [status|on [mask]|off [mask]|reload [mask]|"
        "reset [mask]]\r\n";
    CHAR8 action[kTokenBytes];
    const BOOL hasAction = nextToken(&cursor, action, sizeof(action));
    CHAR8 extra[kTokenBytes];

    if (!hasAction || strEqNoCase(action, "status")) {
        if (nextToken(&cursor, extra, sizeof(extra))) {
            emit(ctx, usage);
            return true;
        }
        DaguCs35l41DspStatus st = {};
        (VOID)dagu_audio_amp_dsp_refresh_status(&st);
        emitLine(emit, ctx,
                 "[audio] amp dsp: loaded=%u empty=%u size=%u flags=0x%x fw=0x%x "
                 "v%u.%u.%u policy=0x%x\r\n",
                 st.pack_loaded ? 1u : 0u, st.pack_empty ? 1u : 0u, (unsigned)st.pack_size,
                 (unsigned)st.pack_flags, (unsigned)st.fw_id,
                 (unsigned)((st.fw_ver >> 16) & 0xFFu), (unsigned)((st.fw_ver >> 8) & 0xFFu),
                 (unsigned)(st.fw_ver & 0xFFu), (unsigned)st.policy_mask);
        const DaguAudioAmpSurvey *survey = dagu_audio_amp_last_survey();
        for (UINT32 index = 0u; index < DAGU_CS35L41_DSP_AMP_COUNT; ++index) {
            const DaguCs35l41DspAmpStatus *amp = &st.amp[index];
            const CHAR8 *name = (survey && survey->amp[index].name) ? survey->amp[index].name
                                                                    : "??";
            emitLine(emit, ctx,
                     "[audio] amp dsp[%u %s]: st=%u halo=%u cal=%u(sel=%u,set=%u) dac=0x%x "
                     "ld=%u res=%u fb=%u rc=%d\r\n",
                     (unsigned)index, name, (unsigned)amp->state, (unsigned)amp->halo_state,
                     amp->cal_valid ? 1u : 0u, (unsigned)amp->cal_r_selected,
                     (unsigned)amp->cal_set_status, (unsigned)amp->dac_src,
                     (unsigned)amp->loads, (unsigned)amp->resumes, (unsigned)amp->fallbacks,
                     (int)amp->last_rc);
        }
        return true;
    }

    CHAR8 maskText[kTokenBytes];
    const BOOL hasMask = nextToken(&cursor, maskText, sizeof(maskText));
    if (nextToken(&cursor, extra, sizeof(extra))) {
        emit(ctx, usage);
        return true;
    }

    if (strEqNoCase(action, "on")) {
        UINT32 mask = 0xFu;
        if (!parseOptionalMask(maskText, hasMask, 1u, 0xFu, &mask)) {
            emit(ctx, usage);
            return true;
        }
        const UINT32 policy = dagu_cs35l41_dsp_get_policy_mask() | mask;
        dagu_cs35l41_dsp_set_policy_mask(policy);
        emitLine(emit, ctx, "[audio] amp dsp: policy=0x%x\r\n",
                 (unsigned)dagu_cs35l41_dsp_get_policy_mask());
        return true;
    }
    if (strEqNoCase(action, "off")) {
        UINT32 mask = 0xFu;
        if (!parseOptionalMask(maskText, hasMask, 0u, 0xFu, &mask)) {
            emit(ctx, usage);
            return true;
        }
        const UINT32 policy = dagu_cs35l41_dsp_get_policy_mask() & ~mask;
        dagu_cs35l41_dsp_set_policy_mask(policy);
        const INT32 rc = dagu_audio_amp_dsp_reset(mask);
        emitLine(emit, ctx, "[audio] amp dsp: off mask=0x%x policy=0x%x rc=%d\r\n",
                 (unsigned)mask, (unsigned)dagu_cs35l41_dsp_get_policy_mask(), (int)rc);
        return true;
    }
    if (strEqNoCase(action, "reload")) {
        UINT32 mask = 0xFu;
        if (!parseOptionalMask(maskText, hasMask, 0u, 0xFu, &mask)) {
            emit(ctx, usage);
            return true;
        }
        const INT32 rc = dagu_audio_amp_dsp_reload(mask);
        emitLine(emit, ctx, "[audio] amp dsp: reload mask=0x%x rc=%d\r\n", (unsigned)mask,
                 (int)rc);
        return true;
    }
    if (strEqNoCase(action, "reset")) {
        UINT32 mask = 0xFu;
        if (!parseOptionalMask(maskText, hasMask, 0u, 0xFu, &mask)) {
            emit(ctx, usage);
            return true;
        }
        const INT32 rc = dagu_audio_amp_dsp_reset(mask);
        emitLine(emit, ctx, "[audio] amp dsp: reset mask=0x%x rc=%d\r\n", (unsigned)mask,
                 (int)rc);
        return true;
    }
    emit(ctx, usage);
    return true;
}

BOOL runAcdb(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx, const CHAR8 *cursor)
{
    const CHAR8 *usage = "[audio] usage: audio.acdb [status|on|off|mask <0..3>]\r\n";
    CHAR8 action[kTokenBytes];
    const BOOL hasAction = nextToken(&cursor, action, sizeof(action));
    CHAR8 extra[kTokenBytes];

    if (!hasAction || strEqNoCase(action, "status")) {
        if (nextToken(&cursor, extra, sizeof(extra))) {
            emit(ctx, usage);
            return true;
        }
        DaguAcdbStatusInfo st = {};
        dagu_acdb_ensure_loaded();
        dagu_acdb_get_status(&st);
        emitLine(emit, ctx,
                 "[audio] acdb: loaded=%u flags=0x%x err=%d policy=0x%x topos=%uB "
                 "reg=%u(rc=%d)\r\n",
                 st.loaded ? 1u : 0u, (unsigned)st.pack_flags, (int)st.pack_errno,
                 (unsigned)st.policy_mask, (unsigned)st.custom_topos_bytes,
                 st.custom_topos_registered ? 1u : 0u, (int)st.custom_topos_rc);
        emitLine(emit, ctx,
                 "[audio] acdb spk: valid=%u topo=0x%x act=0x%x params=%u bytes=%u "
                 "ok=%u fb=%u rc=%d\r\n",
                 st.speaker.valid ? 1u : 0u, (unsigned)st.speaker.topology_id,
                 (unsigned)st.speaker.active_topology_id, (unsigned)st.speaker.param_count,
                 (unsigned)st.speaker.packed_bytes, (unsigned)st.speaker.applied,
                 (unsigned)st.speaker.fallbacks, (int)st.speaker.last_rc);
        emitLine(emit, ctx,
                 "[audio] acdb mic: valid=%u topo=0x%x act=0x%x params=%u bytes=%u "
                 "ok=%u fb=%u rc=%d\r\n",
                 st.mic.valid ? 1u : 0u, (unsigned)st.mic.topology_id,
                 (unsigned)st.mic.active_topology_id, (unsigned)st.mic.param_count,
                 (unsigned)st.mic.packed_bytes, (unsigned)st.mic.applied,
                 (unsigned)st.mic.fallbacks, (int)st.mic.last_rc);
        return true;
    }

    if (strEqNoCase(action, "on") || strEqNoCase(action, "off")) {
        if (nextToken(&cursor, extra, sizeof(extra))) {
            emit(ctx, usage);
            return true;
        }
        dagu_acdb_set_policy_mask(strEqNoCase(action, "on") ? 3u : 0u);
        emitLine(emit, ctx, "[audio] acdb: policy=0x%x\r\n",
                 (unsigned)dagu_acdb_get_policy_mask());
        return true;
    }

    if (strEqNoCase(action, "mask")) {
        CHAR8 maskText[kTokenBytes];
        UINT32 mask = 0u;
        if (!nextToken(&cursor, maskText, sizeof(maskText)) || !parseCount(maskText, &mask) ||
            mask > 3u || nextToken(&cursor, extra, sizeof(extra))) {
            emit(ctx, usage);
            return true;
        }
        dagu_acdb_set_policy_mask(mask);
        emitLine(emit, ctx, "[audio] acdb: policy=0x%x\r\n",
                 (unsigned)dagu_acdb_get_policy_mask());
        return true;
    }

    emit(ctx, usage);
    return true;
}
}  // namespace

extern "C" BOOL dagu_audio_handle_command(const CHAR8 *cmd,
                                          VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx)
{
    if (!cmd || !emit) return false;

    const CHAR8 *cursor = cmd;
    CHAR8 family[kTokenBytes];
    if (!nextToken(&cursor, family, sizeof(family))) return false;
    /* Only the audio family is ours: every other command falls through to the console. */
    if (!strEqNoCase(family, "audio.help") && !strEqNoCase(family, "audio.survey") &&
        !strEqNoCase(family, "audio.amp") && !strEqNoCase(family, "audio.boot") &&
        !strEqNoCase(family, "audio.adsp") && !strEqNoCase(family, "audio.ping") &&
        !strEqNoCase(family, "audio.tone") && !strEqNoCase(family, "audio.hal") &&
        !strEqNoCase(family, "audio.mic") && !strEqNoCase(family, "audio.wcd") &&
        !strEqNoCase(family, "audio.cap") && !strEqNoCase(family, "audio.acdb")) {
        return false;
    }

    if (strEqNoCase(family, "audio.hal")) {
        emitHal(emit, ctx);
        return true;
    }

    if (strEqNoCase(family, "audio.help")) {
        emit(ctx,
             "[audio] commands: audio.survey [run] | audio.amp [probe|nopulse|regs|off|dsp ...] |"
             " audio.tone [mask] [hz] [ms] [gain_db] [slots] [inv] | audio.mic [adc] [ms] |"
             " audio.mic gain [0..20] | audio.wcd [reg <hex>] | audio.cap [adc] [ms] |"
             " audio.boot | audio.adsp | audio.ping | audio.hal | audio.acdb [status|on|off|"
             "mask <0..3>] | audio.help\r\n");
        emit(ctx,
             "[audio] audio.boot starts the ADSP, opens GLINK \"apr_audio_svc\" and runs one"
             " read-only Q6AFE probe (blocking, ~10 s)\r\n");
        emit(ctx,
             "[audio] audio.adsp reprints that report from live SMP2P/GLINK state;"
             " audio.ping repeats the probe\r\n");
        emit(ctx,
             "[audio] audio.tone plays the 4-slot 6.144 MHz TDM sine through the CS35L41s;"
             " defaults 0xf 440 800 -18 0123 1 (mask hz ms gain_db slots inv)\r\n");
        emit(ctx,
             "[audio] audio.tone slot map: 0x1=slot0=BR 0x2=slot1=BL 0x4=slot2=TL 0x8=slot3=TR"
             " (4ch ring ch0..3 are BL,BR,TL,TR)\r\n");
        emit(ctx,
             "[audio] audio.mic captures 2 s of AMIC1/ADC1 (audio.mic <0..3> [ms]); audio.mic"
             " select <0..3> routes one mic into DEC0, audio.mic status prints the hw state,"
             " audio.mic gain [0..20] sets/prints the WCD938x analog gain (default code 12 ="
             " 18.0 dB)\r\n");
        emit(ctx,
             "[audio] audio.wcd brings swr2 + the WCD938x up in the HAL dual-mic mode (cleanup:"
             " ch0=AMIC5/ch1=AMIC1, gain code 12 = 18.0 dB) and prints the codec probe;"
             " audio.wcd reg 3401 reads DIGITAL_CHIP_ID0\r\n");
        emit(ctx,
             "[audio] audio.cap is the HAL input self-test: brings the dual-mic pair up, runs"
             " START_IN/STOP_IN for ms (default 1000) and prints the 2ch capture periods, peak"
             " and 256 KiB input ring; rc=-10 means no period was captured\r\n");
        emit(ctx,
             "[audio] audio.amp dsp [status|on [mask]|off [mask]|reload [mask]|reset [mask]]"
             " drives the CS35L41 Halo DSP policy (mask 0x1..0xf, default 0xf);"
             " audio.acdb [status|on|off|mask <0..3>] sets the ACDB calibration policy\r\n");
        emit(ctx,
             "[audio] audio.amp regs reads the live registers, audio.amp off forces all four"
             " down; the board boots with dagu-audio=3, so nothing above runs unless asked\r\n");
        return true;
    }

    /* audio.tone consumes the whole remaining line itself (six optional fields). */
    if (strEqNoCase(family, "audio.tone")) return runTone(emit, ctx, cursor);

    /* audio.mic consumes the rest of the line too (an optional index, duration or keyword). */
    if (strEqNoCase(family, "audio.mic")) return runMic(emit, ctx, cursor);

    /* audio.wcd also consumes its whole line: an optional `reg <hex>` selects a codec read. */
    if (strEqNoCase(family, "audio.wcd")) return runWcd(emit, ctx, cursor);

    /* audio.cap consumes the rest of the line too (an optional ADC index and duration). */
    if (strEqNoCase(family, "audio.cap")) return runCap(emit, ctx, cursor);

    /* audio.acdb consumes the rest of the line too (an optional action or mask). */
    if (strEqNoCase(family, "audio.acdb")) return runAcdb(emit, ctx, cursor);

    CHAR8 argument[kTokenBytes];
    const BOOL hasArgument = nextToken(&cursor, argument, sizeof(argument));

    if (strEqNoCase(family, "audio.boot")) {
        if (hasArgument) {
            emit(ctx, "[audio] usage: audio.boot\r\n");
            return true;
        }
        DaguAudioPhaseBState state = {};
        const INT32 rc = dagu_audio_boot_and_ping(&state);
        emitLine(emit, ctx, "[audio] audio.boot rc=%d (%s)\r\n", (int)rc,
                 rc == 0 ? "ADSP answered the probe" : "stopped, see stage below");
        emitPhaseB(emit, ctx, &state, false);
        return true;
    }

    if (strEqNoCase(family, "audio.adsp")) {
        if (hasArgument) {
            emit(ctx, "[audio] usage: audio.adsp\r\n");
            return true;
        }
        const DaguAudioPhaseBState *cached = dagu_audio_last_phaseb();
        if (!cached || cached->stage == DaguAudioPhaseBIdle) {
            emit(ctx, "[audio] no Phase B yet: `audio.boot` starts the ADSP\r\n");
            return true;
        }
        DaguAudioPhaseBState state = {};
        dagu_audio_phaseb_refresh(&state);
        emitPhaseB(emit, ctx, &state, true);
        return true;
    }

    if (strEqNoCase(family, "audio.ping")) {
        if (hasArgument) {
            emit(ctx, "[audio] usage: audio.ping\r\n");
            return true;
        }
        if (!dagu_audio_link_open()) {
            emit(ctx, "[audio] ping: \"apr_audio_svc\" is not open: run `audio.boot`\r\n");
            return true;
        }
        DaguAudioPhaseBState state = {};
        const INT32 rc = dagu_audio_apr_ping(&state);
        emitLine(emit, ctx,
                 "[audio] ping rc=%d alive=%u opcode=0x%x status=%d ms=%u count=%u token=%u\r\n",
                 (int)rc, state.pingAlive ? 1u : 0u, (unsigned)state.pingRspOpcode,
                 (int)state.pingRspStatus, (unsigned)state.pingMs, (unsigned)state.pingCount,
                 (unsigned)state.pingToken);
        return true;
    }

    if (strEqNoCase(family, "audio.survey")) {
        if (hasArgument && !strEqNoCase(argument, "run")) {
            emit(ctx, "[audio] usage: audio.survey [run]\r\n");
            return true;
        }
        if (hasArgument) dagu_audio_run_survey();
        emitSurvey(emit, ctx);
        return true;
    }

    /* audio.amp: the bare form prints what the boot survey recorded. */
    if (hasArgument) {
        if (strEqNoCase(argument, "dsp")) return runAmpDsp(emit, ctx, cursor);
        if (strEqNoCase(argument, "regs")) {
            DaguAudioAmpPlayState state = {};
            const INT32 rc = dagu_audio_amp_dump_regs(&state);
            emitLine(emit, ctx, "[audio] amp regs: rc=%d active=0x%x gain=%d db bclk=%u\r\n",
                     (int)rc, (unsigned)state.active_mask, (int)state.gain_db,
                     (unsigned)state.bclk_hz);
            emitAmpChipStates(emit, ctx, &state);
            return true;
        }
        if (strEqNoCase(argument, "off")) {
            const INT32 rc = dagu_audio_amp_power_down(0xFu);
            emitLine(emit, ctx, "[audio] amp off: rc=%d mask=0xf\r\n", (int)rc);
            return true;
        }
        BOOL pulse = false;
        if (strEqNoCase(argument, "probe")) {
            pulse = true;
        } else if (!strEqNoCase(argument, "nopulse")) {
            emit(ctx, "[audio] usage: audio.amp [probe|nopulse|regs|off|dsp ...]\r\n");
            return true;
        }
        dagu_audio_amp_probe_run(pulse, nullptr);
    }
    emitAmp(emit, ctx, dagu_audio_amp_last_survey());
    return true;
}

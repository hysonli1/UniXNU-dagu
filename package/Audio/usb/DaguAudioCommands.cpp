/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* `audio.*` console family for the dagu USB-CDC debug console (M2 Audio Phase A/B/C).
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
 *   audio.help            the list above
 *
 * D-019: "types.h" types only, DebugUtil v2 only (this file formats console text, it does not
 * log), no static constructor -- the only file-scope objects are constant string tables. */
#include "types.h"
#include "../kernel/DaguAudioProbe.h"
#include "../dsp/DaguAudioLink.h"
#include "../dsp/DaguAudioTone.h"
#include "../dsp/DaguAudioStream.h"
#include "../amp/DaguAudioAmpProbe.h"

/* The kernel builds with -nostdlibinc, so the libc++ wrappers (<cstdarg>/<cstdio>) are not on
 * the include path. <stdarg.h> is the compiler's own header and the one function this file
 * needs (vsnprintf) is a libkern export; both are spelled here rather than pulled from a
 * hosted header. UINTN is the pointer-width length the ABI expects. */
#include <stdarg.h>

extern "C" int vsnprintf(CHAR8 *out, UINTN size, const CHAR8 *format, va_list args)
    __attribute__((format(printf, 3, 0)));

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

/* patches/xnu/dagu-audio-addon-mount.patch exports these two as plain C `int` in kernel .data:
 * they are the stage/status the audio addon union-mount recorded at boot. Weak, so a kernel
 * built without the patch still links (they then read as 0/0). D-019 exception: the ABI *is*
 * the kernel C symbol, so each declaration keeps the patch's exact `int` spelling. */
extern "C" int dagu_audio_hal_stage __attribute__((weak_import));
extern "C" int dagu_audio_hal_status __attribute__((weak_import));

/* libDaguAudioHal.a (force-loaded by CONFIG_XNU_EXTRA_LD_ARCHIVES): the DaguAudio IOService the
 * AudioServerPlugIn opens. Weak for the same reason -- the console links either way. */
extern "C" BOOL dagu_audio_service_published(VOID) __attribute__((weak_import));
extern "C" UINT32 dagu_audio_service_client_opens(VOID) __attribute__((weak_import));

/* One `audio.hal` report: the boot's mount result, the service the plug-in will match, the
 * 19.2 MHz host-clock patch and the streaming engine's drain-side counters. Everything here is
 * a cached read -- it never touches hardware, so it is safe to run at any time. */
VOID emitHal(VOID (*emit)(VOID *, const CHAR8 *), VOID *ctx)
{
    const INT32 stage = (&dagu_audio_hal_stage) ? (INT32)dagu_audio_hal_stage : 0;
    const INT32 status = (&dagu_audio_hal_status) ? (INT32)dagu_audio_hal_status : 0;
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

    emitLine(emit, ctx,
             "[audio] stream: init=%u active=%u starts=%u stops=%u written=%llu consumed=%llu "
             "sent=%u done=%u underruns=%u silence=%u rc=%d stage=%d\r\n",
             stats.initialized ? 1u : 0u, stats.out_active ? 1u : 0u, (unsigned)stats.start_count,
             (unsigned)stats.stop_count, (unsigned long long)stats.out_written,
             (unsigned long long)stats.out_consumed, (unsigned)stats.periods_sent,
             (unsigned)stats.periods_done, (unsigned)stats.underruns,
             (unsigned)stats.silence_periods, (int)stats.last_rc, (int)stats.last_stage);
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
        !strEqNoCase(family, "audio.tone") && !strEqNoCase(family, "audio.hal")) {
        return false;
    }

    if (strEqNoCase(family, "audio.hal")) {
        emitHal(emit, ctx);
        return true;
    }

    if (strEqNoCase(family, "audio.help")) {
        emit(ctx,
             "[audio] commands: audio.survey [run] | audio.amp [probe|nopulse|regs|off] |"
             " audio.tone [mask] [hz] [ms] [gain_db] [slots] [inv] | audio.boot |"
             " audio.adsp | audio.ping | audio.hal | audio.help\r\n");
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
             "[audio] audio.amp regs reads the live registers, audio.amp off forces all four"
             " down; the board boots with dagu-audio=3, so nothing above runs unless asked\r\n");
        return true;
    }

    /* audio.tone consumes the whole remaining line itself (six optional fields). */
    if (strEqNoCase(family, "audio.tone")) return runTone(emit, ctx, cursor);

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
            emit(ctx, "[audio] usage: audio.amp [probe|nopulse|regs|off]\r\n");
            return true;
        }
        dagu_audio_amp_probe_run(pulse, nullptr);
    }
    emitAmp(emit, ctx, dagu_audio_amp_last_survey());
    return true;
}

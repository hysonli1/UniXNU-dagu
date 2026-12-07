/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* `audio.*` console family for the dagu USB-CDC debug console (M2 Audio Phase A).
 *
 * The dispatcher in package/UsbDagu/DaguUsbCdc.cpp calls this next to
 * dagu_sensors_handle_command(), through a weak import, so a kernel built without
 * package/Audio still answers every command it already owned. This file owns no hardware and
 * no thread: it prints the cached survey and, for the two `run` forms, asks the probe in
 * package/Audio/kernel to take another read-only snapshot on the calling (USB) thread.
 *
 * Commands:
 *   audio.survey          the cached ADSP read-only survey
 *   audio.survey run      re-run the read-only survey, then print it
 *   audio.amp             the cached GENI bus diagnosis and the four CS35L41 ids
 *   audio.amp probe       re-run the amplifier probe with the active-high reset pulse
 *   audio.amp nopulse     re-run it reading DEVID/REVID without touching the reset lines
 *   audio.help            the list above
 *
 * D-019: "types.h" types only, DebugUtil v2 only (this file formats console text, it does not
 * log), no static constructor -- the only file-scope objects are constant string tables. */
#include "types.h"
#include "../kernel/DaguAudioProbe.h"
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
             "[audio] cmd-db: ok=%u entries=%u lcx.lvl=0x%x lmx.lvl=0x%x turbo=%u@%u\r\n",
             survey->cmdDbOk ? 1u : 0u, (unsigned)survey->cmdDbEntries,
             (unsigned)survey->lcxAddr, (unsigned)survey->lmxAddr,
             (unsigned)survey->turboLevel, (unsigned)survey->turboWord);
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
        !strEqNoCase(family, "audio.amp")) {
        return false;
    }

    if (strEqNoCase(family, "audio.help")) {
        emit(ctx,
             "[audio] commands: audio.survey | audio.survey run | audio.amp |"
             " audio.amp probe | audio.amp nopulse | audio.help\r\n");
        emit(ctx,
             "[audio] Phase A is read-only: no QMP write, no RPMh vote, no carveout map,"
             " no ADSP start\r\n");
        return true;
    }

    CHAR8 argument[kTokenBytes];
    const BOOL hasArgument = nextToken(&cursor, argument, sizeof(argument));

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
        BOOL pulse = false;
        if (strEqNoCase(argument, "probe")) {
            pulse = true;
        } else if (!strEqNoCase(argument, "nopulse")) {
            emit(ctx, "[audio] usage: audio.amp [probe|nopulse]\r\n");
            return true;
        }
        dagu_audio_amp_probe_run(pulse, nullptr);
    }
    emitAmp(emit, ctx, dagu_audio_amp_last_survey());
    return true;
}

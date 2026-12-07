/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) M2 Audio Phase A: the read-only bring-up survey.
 *
 * Two independent halves, one entry point (`dagu_audio_probe`, gated by the boot argument
 * `dagu-audio=<mask>` bit 0/bit 1 of DaguAudioBoard.h):
 *
 *   ADSP  the LPASS image as the boot loader left it -- SMEM items, SMP2P inbound bits, the
 *         ADSP crash-reason item, the AOSS QMP mailbox descriptor, the RPMh command DB's
 *         lcx/lmx level resources, the secure-world PAS opinion on PAS id 1, and the
 *         firmware itself (`image/adsp.mdt` + `adsp.b00..bNN`) read through the UFS FAT32
 *         volume and parsed with the ELF32 relocation math. Nothing is written to QMP, no
 *         RPMh vote is cast, the ADSP carveout is never mapped and the ADSP is never
 *         started: every field below is a *read* or an arithmetic result of reads.
 *
 *   AMP   the four CS35L41 on QUPv3 wrap0 (package/Audio/amp, dagu_audio_amp_probe_run):
 *         the two GENI serial engines' state and each amplifier's DEVID/REVID.
 *
 * The survey runs once, on one background kernel thread, and then never again unless a
 * console user asks for it (`audio.survey run`); the cached copy is what `audio.survey`
 * prints. Zero-initialised POD, so no object of this module contributes a static
 * constructor. */
#ifndef DAGU_AUDIO_PROBE_H
#define DAGU_AUDIO_PROBE_H

#include "types.h"
#include "../amp/DaguAudioAmpProbe.h"

#ifdef __cplusplus
extern "C" {
#endif

/* SMEM items 423/429/443/478/479/480 (crash reason, SMP2P out/in, the three GLINK items). */
#define DAGU_AUDIO_SURVEY_ITEMS 6u
/* The crash reason is read as at most 48 bytes of printable text (s0-facts.md 3.2). */
#define DAGU_AUDIO_CRASH_TEXT   48u
/* "modem_a" / "modem" / "modem_b" and a NUL. */
#define DAGU_AUDIO_PART_NAME    16u

/* One SMEM item of the APPS<->ADSP partition: where it is and how big, nothing else. */
typedef struct {
    UINT16 item;
    BOOL present;
    UINT32 offset; /* from the SMEM base */
    UINT32 size;
} DaguAudioSmemItem;

/* Everything the Phase A survey found. Fields are filled in step order; a step that could
 * not run leaves its group zero (and its `*_ok`/`present` flag false), never a guess. */
typedef struct {
    BOOL ran;      /* a survey has completed and this copy is what it found */
    UINT32 mask;   /* DAGU_AUDIO_MASK_* the survey was asked to cover */

    /* ---- SMEM partition (APP-SMEM host 0 <-> ADSP host 2) ---- */
    BOOL smemMapped;
    INT32 partitionRc;     /* qcom_smem_partition(): 0 = usable, negative = error */
    UINT32 partitionSize;
    DaguAudioSmemItem item[DAGU_AUDIO_SURVEY_ITEMS];
    BOOL mutexTaken;       /* the TCSR SMEM hardware mutex was acquired for the walk */
    UINT32 mutexWaits;     /* spins spent before it was taken */

    /* ---- PAS_IS_SUPPORTED(1) over SMCCC v2 (read-only opinion, no boot) ---- */
    BOOL pasCalled;
    INT64 pasStatus;       /* x0: 0 = the call completed, negative = SCM error */
    UINT64 pasSupported;   /* x1: nonzero = the secure world knows PAS id 1 */
    UINT32 pasResumes;     /* INTERRUPTED continuations the call needed */

    /* ---- SMP2P inbound item "slave-kernel" bits ---- */
    INT32 smp2pRc;         /* qcom_smp2p_check_in() / in_bits(): 0 = read */
    UINT32 smp2pBits;

    /* ---- ADSP crash reason (item 423, first 48 bytes, ASCII filtered) ---- */
    BOOL crashPresent;
    UINT32 crashSize;
    CHAR8 crashText[DAGU_AUDIO_CRASH_TEXT + 1u];

    /* ---- AOSS QMP descriptor, read only (ram[0] is the magic) ---- */
    INT32 qmpRc;           /* qcom_qmp_probe(): 0 = usable descriptor */
    UINT32 qmpMagic;
    UINT32 qmpVersion;
    UINT32 qmpLinkUp;
    UINT32 qmpChannelUp;
    UINT32 qmpOpen;

    /* ---- RPMh command DB: the two level resources and the TURBO level, computed only ---- */
    BOOL cmdDbOk;          /* header magic/version and table geometry validated */
    UINT32 cmdDbEntries;
    BOOL lcxFound;
    BOOL lmxFound;
    UINT32 lcxAddr;        /* RPMh resource address of lcx.lvl */
    UINT32 lmxAddr;        /* RPMh resource address of lmx.lvl */
    BOOL turboFound;       /* 384 appears in the resource data section */
    UINT32 turboLevel;     /* the TURBO level value the board would vote (384) */
    UINT32 turboWord;      /* its 32-bit word index in the data section */

    /* ---- ADSP firmware through the UFS FAT32 volume ---- */
    BOOL ufsSymbols;       /* native_ufs_part_find/read were linked in */
    CHAR8 firmwarePart[DAGU_AUDIO_PART_NAME]; /* partition the image was found in */
    BOOL fatMounted;
    BOOL mdtFound;
    INT32 mdtRc;           /* qcom_mdt_parse(): 0 = parsed */
    UINT32 mdtBytes;
    UINT64 mdtMinPaddr;
    UINT64 mdtRelocSpan;
    UINT32 mdtPieces;      /* program headers = .mdt + .b00..bNN pieces */
    BOOL carveoutOk;       /* reloc_span fits DAGU_ADSP_CARVEOUT_SIZE */
    UINT32 segmentFiles;   /* image/adsp.b00.. entries actually found */
    UINT64 segmentBytes;

    /* ---- four CS35L41 (package/Audio/amp) ---- */
    DaguAudioAmpSurvey amp;
} DaguAudioSurvey;

/* Entry point called from the board glue (Display/DaguDisplayGlue.cpp, next to
 * dagu_sensors_probe). Parses `dagu-audio=<mask>`, opens the TAG_AUDIO sub-bits, starts the
 * one survey thread and returns: it never blocks the boot path and never keeps a thread. */
VOID dagu_audio_probe(VOID);

/* Re-runs the same read-only survey on the calling thread (the `audio.survey run` console
 * command). Ignored when a survey is already running; the mask of the boot argument is
 * reused, or both halves when the board booted without `dagu-audio=`. */
VOID dagu_audio_run_survey(VOID);

/* The cached survey. Never NULL: before the first run it reports ran = FALSE. */
const DaguAudioSurvey *dagu_audio_last_survey(VOID);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_AUDIO_PROBE_H */

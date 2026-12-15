/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) M2 Audio Phase B: boot the ADSP (PAS id 1) and hand the link
 * to the GLINK/APR layers of the next wave.
 *
 * The sequence is the one this board's bring-up has already been verified against, step by step
 * (refs/other/SM8150_UniXNU-j716f-Denis0x00/package/audio/J716fAdspProbe.cpp:757-970,
 * bootAdspLocked), with the three dagu-specific differences of _work/modules/audio/s0-facts.md
 * §3.3 applied: the carveout is 0x8bb00000 + 0x2500000, the firmware comes from a FAT32 volume,
 * and every RPMh request goes through Active TCS 1 (TCS 0 is the console's own).
 *
 *   1  map SMEM (0x80900000 + 2 MiB), TCSR (0x01f40000), IPCC (0x00408000) and AOSS QMP
 *      (0x0c300000), and keep SMEM + IPCC mapped: the console, the doorbell helper and wave 2's
 *      GLINK poll all reuse those two windows.
 *   2  find the modem_a -> modem -> modem_b partition, mount its FAT32 volume, read
 *      image/adsp.mdt and parse the ELF32 program headers; the loadable set must fit
 *      DAGU_ADSP_CARVEOUT_SIZE (37 MiB = 0x2500000 on this board).
 *   3  allocate SMEM item 429 ("master-kernel") under the TCSR SMEM hardware mutex and publish
 *      our SMP2P outbound item, then ring LPASS/SMP2P once so the ADSP learns we exist.
 *   4  enable the IPCC receive doorbells (AOP/GLINK, LPASS/GLINK, LPASS/SMP2P) and try to attach
 *      GIC SPI 229 (INTID 261) through the weakly imported armcpu_spi_attach(); a kernel without
 *      it simply polls, which is why the failure is recorded instead of fatal.
 *   5  AOSS QMP handshake, then {class: image, res: load_state, name: adsp, val: on}.
 *   6  command-database survey and the lcx.lvl / lmx.lvl TURBO (384) proxy vote on TCS 1.
 *   7  the whole PAS sequence, in one qcomPasLoad() call with kQcomPasAdspPolicy
 *      (package/_Qcom/scm/QcomPas.h): metadata in a physically contiguous buffer cleaned to the
 *      point of coherency, PAS_INIT_IMAGE(1, meta_pa), PAS_MEM_SETUP(1, 0x8bb00000, 0x2500000),
 *      one write-combined mapping of the carveout through which every PT_LOAD piece is zeroed to
 *      p_memsz and filled with p_filesz bytes of image/adsp.bNN, a clean to PoC, **unmap before
 *      the AUTH call**, then PAS_AUTH_AND_RESET(1). The four policy axes this board measured
 *      (metadata in DMA32, MEM_SETUP of the whole carveout, pieces at p_paddr - min_paddr,
 *      per-segment zero-fill, span from the length, PoC clean, metadata retained past auth) are
 *      the loader's input, not folklore here.
 *  11  poll (50 ms, 5 s) for SMP2P item 443 "slave-kernel" READY/HANDOVER, recording item 423
 *      as soon as a crash reason appears, and remember the SMEM GLINK items 478/479/480 so the
 *      caller can open QcomGlink on the windows this unit already mapped.
 *  12  once HANDOVER is up, drop the two proxy votes (TCS 1, index 0).
 *
 * The whole thing is idempotent: a second call after a successful boot copies the recorded state
 * and returns 0 without touching a register, and concurrent calls are refused with
 * DaguAdspBusy. It blocks the calling thread for up to ~7 s on a cold boot (the ADSP poll plus
 * the two QMP deadlines), so the console runs it on its own thread. */
#ifndef DAGU_ADSP_LOAD_H
#define DAGU_ADSP_LOAD_H

#include "types.h"
#include "../board/DaguAudioBoard.h"
#include "DaguRpmhVote.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Crash reason: 48 printable bytes plus a NUL (the item itself may be longer). */
#define DAGU_ADSP_CRASH_TEXT      48u
/* image/adsp.mdt is 8220 B on this board; 32 KiB also covers a much larger hash table. */
#define DAGU_ADSP_MDT_BYTES       0x8000u
/* One adsp.bNN piece is copied through one 64 KiB bounce buffer. */
#define DAGU_ADSP_CHUNK_BYTES     0x10000u
/* The metadata blob handed to PAS_INIT_IMAGE (header + hash) in one page-aligned buffer. */
#define DAGU_ADSP_META_MAX        0x10000u
/* Partition name field ("modem_a" / "modem" / "modem_b" and a NUL). */
#define DAGU_ADSP_PART_NAME       16u
/* The ADSP gets 5 s to publish READY/HANDOVER, polled every 50 ms. */
#define DAGU_ADSP_BOOT_TIMEOUT_MS 5000u
#define DAGU_ADSP_POLL_MS         50u
/* QMP handshake and message deadlines (the reference board's values). */
#define DAGU_ADSP_QMP_OPEN_MS     2000u
#define DAGU_ADSP_QMP_SEND_MS     1500u

/* The step a boot reached. On failure `stage` is the negated value of the step that failed, so
 * one signed number says both where it got to and where it stopped. */
enum {
    DaguAdspStageIdle = 0,
    DaguAdspStageMapped = 1,
    DaguAdspStageFirmware = 2,
    DaguAdspStageSmp2p = 3,
    DaguAdspStageDoorbells = 4,
    DaguAdspStageQmp = 5,
    DaguAdspStageRails = 6,
    DaguAdspStageMeta = 7,
    DaguAdspStageMemSetup = 8,
    DaguAdspStageLoaded = 9,
    DaguAdspStageStarted = 10,
    DaguAdspStageUp = 11,
};

enum {
    DaguAdspOk = 0,
    DaguAdspArgument = -1,   /* null output */
    DaguAdspBusy = -2,       /* another thread is inside dagu_audio_adsp_boot() */
};

/* Everything the boot did, filled in step order. A step that could not run leaves its group
 * zero (and its flag false); nothing here is a guess. `stage`/`rc` are the summary: rc == 0
 * means the ADSP is up (or already was) and `bootMs` is the time the ADSP took to answer. */
typedef struct {
    INT32 stage;                 /* DaguAdspStage*, negated when that step failed */
    INT32 rc;                    /* 0 = booted; otherwise the first failure */

    /* ---- 1. windows ---- */
    BOOL smemMapped;
    BOOL tcsrMapped;
    BOOL ipccMapped;
    BOOL qmpMapped;
    BOOL smemMutexTaken;         /* the TCSR mutex was held for the item allocation */
    UINT32 smemMutexWaits;       /* spins spent before it was taken */

    /* ---- 2. firmware through the UFS FAT32 volume ---- */
    BOOL ufsSymbols;             /* native_ufs_part_find/read were linked in */
    BOOL fatMounted;
    CHAR8 firmwarePart[DAGU_ADSP_PART_NAME]; /* partition the image came from */
    BOOL mdtFound;
    INT32 mdtRc;                 /* qcom_mdt_parse() */
    UINT32 mdtBytes;
    UINT64 mdtMinPaddr;
    UINT64 mdtRelocSpan;
    UINT32 mdtPieces;            /* program headers = .mdt + adsp.b00..bNN */
    BOOL carveoutOk;             /* the loadable span fits the 37 MiB carveout */

    /* ---- 3. APPS <-> ADSP SMP2P ---- */
    INT32 smp2pRc;               /* qcom_smem_partition() of the ADSP partition */
    BOOL smp2pOutReady;          /* item 429 "master-kernel" published */
    UINT32 smp2pOutOffset;
    UINT32 smp2pOutSize;

    /* ---- 4. doorbells ---- */
    BOOL ipccArmed;              /* the three RECV_ENABLE writes went out */
    BOOL spiAttached;            /* armcpu_spi_attach(261) accepted; FALSE = polled */
    UINT32 ipccEvents;           /* doorbells drained so far (bit per client/signal) */

    /* ---- 5. AOSS QMP ---- */
    BOOL qmpOk;                  /* the handshake opened and the load_state message went out */
    INT32 qmpRc;
    UINT32 qmpMagic;

    /* ---- 6. RPMh proxy vote ---- */
    BOOL rpmhOk;
    INT32 rpmhRc;
    UINT32 lcxIndex;             /* the index voted (7 on this board's table) */
    UINT32 lmxIndex;
    DaguAudioCmdDbInfo cmddb;    /* what the survey found, TURBO indices included */

    /* ---- 7./8. PAS ---- */
    UINT64 metaBytes;            /* qcom_mdt_metadata_size() */
    UINT64 metaPa;               /* physical address handed to the secure world */
    INT32 pasInitRc;
    INT32 pasMemRc;
    UINT32 pasMemSetupBytes;     /* the size PAS_MEM_SETUP was told about */
    UINT32 segmentsLoaded;       /* loadable segments copied */
    UINT64 segmentBytes;         /* bytes of .bNN read from the volume */
    BOOL carveoutUnmapped;       /* the carveout was released before PAS_AUTH_AND_RESET */
    INT32 pasAuthRc;

    /* ---- 11. the ADSP's answer ---- */
    BOOL smp2pReady;             /* slave-kernel READY was seen */
    BOOL smp2pHandover;          /* ... and HANDOVER followed */
    UINT32 smp2pBits;            /* the last value of slave-kernel */
    UINT32 pollRounds;
    BOOL crashPresent;
    UINT32 crashSize;
    CHAR8 crashReason[DAGU_ADSP_CRASH_TEXT + 1u];
    UINT32 bootMs;               /* READY to the last poll, as the ADSP took to come up */

    /* ---- GLINK items, so wave 2 opens the transport on the windows already mapped ---- */
    BOOL glinkItemsFound;
    UINT32 smemGlinkDescOff, smemGlinkDescSize;  /* item 478: the FIFO descriptor words */
    UINT32 smemGlinkTxOff, smemGlinkTxSize;      /* item 479: our FIFO (APPS -> ADSP) */
    UINT32 smemGlinkRxOff, smemGlinkRxSize;      /* item 480: the ADSP's FIFO (ADSP -> APPS) */

    /* ---- 12. cleanup ---- */
    BOOL unvoted;                /* the proxy votes were dropped after HANDOVER */
} DaguAdspBootState;

/* Brings the ADSP up. Idempotent (a booted ADSP returns 0 immediately) and serialised
 * (DaguAdspBusy for a second concurrent caller). Fills *out even on failure. */
INT32 dagu_audio_adsp_boot(DaguAdspBootState *out);

/* TRUE once a boot has succeeded. */
BOOL dagu_audio_adsp_booted(VOID);

/* The recorded state of the last boot (never null; reports rc != 0 before the first attempt). */
const DaguAdspBootState *dagu_audio_adsp_last_boot(VOID);

/* PAS_SHUTDOWN(1), the step the boot sequence never had: stops the ADSP through the secure world
 * so a wedged or half-loaded remote can be retried. Clears the retained metadata descriptor and
 * the "booted" latch on success, so the next dagu_audio_adsp_boot() runs the full sequence again
 * (a second PAS_AUTH_AND_RESET over a live ADSP would be refused). Returns QcomPasOk (0) on
 * success, a QcomPas* code otherwise; safe to call when no boot has happened. Blocking, bounded
 * by the SCM transport's own budget, so run it on the same thread as the boot, never in an
 * interrupt. */
INT32 dagu_audio_adsp_shutdown(VOID);

/* Rings one IPCC doorbell: the id is (client << 16) | signal (QcomScm.h's QcomIpccId). Wave 2
 * uses this for its GLINK kick; the audio bits are QCOM_IPCC_CLIENT_{AOP,LPASS} and
 * QCOM_IPCC_SIGNAL_{GLINK_QMP,SMP2P}. No-op before the IPCC window is mapped. */
VOID dagu_audio_ipcc_ring(UINT32 client, UINT32 signal);

/* The SMEM GLINK items the boot observed, in image offsets. Any of the four may be null. Returns
 * 0 when the items were present at boot, a negative value when the boot has not looked yet. */
INT32 dagu_audio_adsp_get_smem_glink(UINT32 *rx_off, UINT32 *rx_size, UINT32 *tx_off,
                                     UINT32 *tx_size);

/* The mapped SMEM window (2 MiB at 0x80900000), so GLINK can address an item by offset without
 * mapping it again; null before the boot mapped it. */
volatile UINT8 *dagu_audio_adsp_smem_window(VOID);

/* The mapped IPCC window (0x1000 at 0x00408000), for a GLINK/doorbell layer that would rather
 * read RECV_ID itself; null before the boot mapped it. */
volatile UINT8 *dagu_audio_adsp_ipcc_window(VOID);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_ADSP_LOAD_H */

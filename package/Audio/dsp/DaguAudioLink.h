/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) M2 Audio Phase B: the GLINK transport to the ADSP and a
 * read-only APR/Q6AFE liveness probe.
 * Layer: package/Audio/dsp/DaguAdspLoad.{h,cpp} boots PAS id 1 and leaves the ADSP answering on
 * SMP2P; package/Audio/ipc/QcomGlink.{h,c} is the allocation-free GLINK state machine; this unit
 * is the piece in between and the one that owns the SMEM items of the link:
 *
 *   1. dagu_audio_adsp_boot()                    (idempotent: an ADSP already up is reused)
 *   2. dagu_audio_smmu_bypass_adsp()             (SID 0x1801 through the shared bypass bank)
 *   3. items 478/479 allocated by the APPS under the TCSR SMEM mutex, exactly as the reference
 *      board does (J716fAdspProbe.cpp:951-964):
 *        item 478  4-word descriptor, 32 bytes allocated (16 used)
 *                  word 0 tx_tail  word 1 tx_head  word 2 rx_tail  word 3 rx_head
 *        item 479  our TX FIFO, 0x4000 bytes (APPS -> ADSP)
 *        item 480  the ADSP's RX FIFO, created by the ADSP *after* its firmware comes up: the
 *                  poll loop watches the item table for it and binds it with qcom_glink_set_rx()
 *      then VERSION handshake -> OPEN "apr_audio_svc" -> 8 x 512 B RX intents -> wait for
 *      local_open && remote_open (3000 ms, 5 ms rounds, IPCC drained and SMP2P/item 423 checked
 *      every round).
 *   4. one AFE_PORT_CMD_GET_PARAM_V2 against the tertiary TDM RX0 port (0x9020), a read-only
 *      query the ADSP always answers: AFE_PORT_CMDRSP_GET_PARAM_V2 on success or a basic
 *      response carrying our opcode. Either reply proves APR v2, Q6AFE and the ADSP scheduler
 *      are alive; the packet builders/decoders live in package/Audio/ipc/DaguQ6Apr.{h,c}.
 *
 * The doorbell is dagu_audio_ipcc_ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP),
 * the one the boot already armed on GIC SPI 229. After the channel opens one kernel thread polls
 * the link every 5 ms for the rest of the boot, which is what lets `audio.ping` inject another
 * probe from the console long after dagu_audio_boot_and_ping() returned.
 *
 * D-019: "types.h" spellings only, DebugUtil v2 only, no static constructor (every file-scope
 * object is a zero-initialised POD, so scripts/dagu/dagu-audio.py still sees 0
 * __DATA,__mod_init_func and 0 __GLOBAL__sub_I_*). */
#ifndef DAGU_AUDIO_LINK_H
#define DAGU_AUDIO_LINK_H

#include "types.h"
#include "DaguAdspLoad.h"
#include "DaguRpmhVote.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Item 478 holds the four descriptor words; the reference allocates 32 bytes for it. */
#define DAGU_AUDIO_GLINK_DESC_BYTES   32u
/* Item 479 is our FIFO; 16 KiB is the reference board's size and what the ADSP expects. */
#define DAGU_AUDIO_GLINK_FIFO_BYTES   0x4000u
/* A FIFO that the item table reports shorter than this is not a FIFO yet. */
#define DAGU_AUDIO_GLINK_RX_MIN       256u
/* Deadlines: channel open and the AFE probe round trip (QcomGlink/APR layers, not the boot). */
#define DAGU_AUDIO_GLINK_OPEN_MS      3000u
#define DAGU_AUDIO_APR_PING_MS        2000u
#define DAGU_AUDIO_LINK_POLL_MS       5u
/* The TDM config parameter we ask GET_PARAM_V2 for (struct afe_param_id_tdm_cfg + header). */
#define DAGU_AUDIO_APR_PROBE_PARAM    36u

/* Where Phase B stopped. On failure `stage` is the negated value of the step that failed, so
 * one signed number says both how far it got and where it stopped (DaguAdspStage* naming). */
enum {
    DaguAudioPhaseBIdle = 0,
    DaguAudioPhaseBBooted = 1,   /* PAS boot (or an already booted ADSP) */
    DaguAudioPhaseBSmmu = 2,     /* the ADSP stream is bypassed */
    DaguAudioPhaseBSmem = 3,     /* items 478/479 ready, descriptor bound */
    DaguAudioPhaseBVersion = 4,  /* GLINK VERSION acknowledged */
    DaguAudioPhaseBOpen = 5,     /* "apr_audio_svc" open on both sides */
    DaguAudioPhaseBPing = 6,     /* the AFE probe went out */
    DaguAudioPhaseBReady = 7,    /* ... and the ADSP answered it */
};

/* Return codes of this unit (QcomGlink has its own, DaguAdsp* the boot's). */
enum {
    DaguAudioLinkOk = 0,
    DaguAudioLinkArgument = -1,     /* null output where one was required */
    DaguAudioLinkBusy = -2,         /* another thread is inside boot_and_ping/apr_ping */
    DaguAudioLinkNoSmem = -3,       /* the boot's SMEM window or partition is missing */
    DaguAudioLinkNoItem = -4,       /* items 478/479 could not be allocated or found too small */
    DaguAudioLinkNoChannel = -5,    /* qcom_glink_open_apr() had no channel slot */
    DaguAudioLinkNotOpen = -6,      /* "apr_audio_svc" was never opened */
    DaguAudioLinkSendFailed = -7,   /* the probe packet could not be queued */
    DaguAudioLinkTimeout = -8,      /* no reply within DAGU_AUDIO_APR_PING_MS */
    DaguAudioLinkNoProbe = -9,      /* a reply came but was not a probe answer */
};

/* Everything Phase B did plus the ping bookkeeping. `out` may be null everywhere; the module
 * keeps its own copy that audio.adsp prints. */
typedef struct {
    INT32 stage;                 /* DaguAudioPhaseB* (negated when that step failed) */
    INT32 rc;                    /* 0 = the link is up and the ADSP answered the probe */
    UINT32 elapsedMs;            /* wall time of the whole boot_and_ping call */

    DaguAdspBootState boot;      /* the PAS/QMP/RPMh/SMP2P report of step 1 */
    DaguAudioSmmuInfo smmu;      /* the stream match of step 2 */

    /* ---- GLINK transport ---- */
    BOOL glinkReady;             /* FIFOs bound and the state machine initialised */
    BOOL versionAcked;           /* the ADSP acknowledged VERSION 1 */
    BOOL aprLocalOpen;           /* our OPEN of "apr_audio_svc" went out */
    BOOL aprRemoteOpen;          /* the ADSP opened its side */
    UINT32 txPackets;            /* channel tx/rx packet counters */
    UINT32 rxPackets;
    UINT32 txDescSize;           /* item 478 bytes as the item table reports them */
    UINT32 txFifoSize;           /* item 479 */
    UINT32 rxFifoSize;           /* item 480 (0 until the ADSP creates it) */
    UINT32 openMs;               /* time from GLINK init to local_open && remote_open */
    INT32 linkRc;                /* last qcom_glink_poll() result, for the console */
    UINT32 smp2pBits;            /* "slave-kernel" bits as of the last round */
    BOOL crashPresent;           /* item 423 held something during the wait */
    CHAR8 crashReason[DAGU_ADSP_CRASH_TEXT + 1u];

    /* ---- APR probe ---- */
    BOOL pingSent;               /* a probe packet went out at least once */
    BOOL pingAlive;              /* the ADSP answered the probe opcode */
    UINT32 pingRspOpcode;        /* the opcode it answered with */
    UINT32 pingRspStatus;        /* 0 = success, otherwise the APR/AFE error */
    UINT32 pingMs;               /* round trip of the last probe */
    UINT32 pingCount;            /* probes sent (audio.ping adds to this) */
    UINT32 pingToken;            /* APR token of the last probe */
} DaguAudioPhaseBState;

/* Steps 1-4 of the header comment. Runs on the calling thread (the boot thread when bit 2 of
 * `dagu-audio=` is set, or the USB thread for `audio.boot`) and returns 0 once the ADSP answered
 * the probe. Fills *out even on failure; a second concurrent call returns DaguAdspBusy. */
INT32 dagu_audio_boot_and_ping(DaguAudioPhaseBState *out);

/* Sends one more read-only AFE probe on the already open "apr_audio_svc" and waits for the
 * answer (`audio.ping`). Updates the module's cached state and *out when it is not null.
 * DaguAudioLinkNotOpen when the link was never opened. */
INT32 dagu_audio_apr_ping(DaguAudioPhaseBState *out);

/* The cached Phase B state (never null; stage Idle before the first attempt). */
const DaguAudioPhaseBState *dagu_audio_last_phaseb(VOID);

/* Copies the cached state into *out and refreshes the live half (SMP2P bits, item 423 crash
 * reason, GLINK counters) from the ADSP's SMEM/IPCC right now -- `audio.adsp`. */
VOID dagu_audio_phaseb_refresh(DaguAudioPhaseBState *out);

/* TRUE once the APR channel is open on both sides (the USB commands use it to refuse a ping
 * with a clear message instead of a timeout). */
BOOL dagu_audio_link_open(VOID);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_AUDIO_LINK_H */

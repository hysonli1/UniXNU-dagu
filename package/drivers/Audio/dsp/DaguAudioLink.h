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
/* The ADSP grants the channel's RX intents a few ms *after* the OPEN handshake
 * completes. Phase B sent its first packet 6 ms after "open" and got QcomGlinkAgain,
 * which the retry path reported as a probe failure even though the ADSP was healthy; the
 * open path now waits for the first remote intent (5 ms rounds) before it declares the
 * link usable, so the very first audio.boot packet goes out. */
#define DAGU_AUDIO_INTENT_WAIT_MS     500u
/* Reply payload buffer of dagu_audio_link_send_apr(): one 512-byte APR intent. */
#define DAGU_AUDIO_APR_REPLY_BYTES    512u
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
    UINT32 remoteIntents;        /* remote RX intents we may send into (0 = the ADSP has not
                                  * granted one yet; see DAGU_AUDIO_INTENT_WAIT_MS) */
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

/* TRUE while the APR channel is open on both sides *and* the ADSP has not published its
 * SMP2P FATAL bit (the USB commands use it to refuse a ping with a clear message instead of a
 * timeout). This is a lock-free read of the state that serviceLink() maintains under the link
 * lock, so the Phase D period loop may call it at 500 Hz without touching that lock. */
BOOL dagu_audio_link_open(VOID);

/* TRUE once the ADSP published its SMP2P FATAL bit: the DSP side is gone, so every APR send
 * fails fast with DaguAudioLinkNotOpen instead of spending its retry budget on a dead link.
 * A fresh dagu_audio_boot_and_ping() rebuild (PAS boot re-run) clears it. */
BOOL dagu_audio_link_fatal(VOID);

/* ---- generic APR traffic for the Phase C playback engine (package/Audio/dsp/DaguAudioTone.cpp)
 *
 * boot_and_ping()/apr_ping() keep the token-matched probe path they always had; the entry
 * points below are the same transport with the payload handed to the caller:
 *
 *   send_apr()      one packet out, block until the reply carrying `token` comes back (or the
 *                   timeout). Reports the reply opcode, the APR status for a basic response, and
 *                   copies the reply payload. rsp_status is 0 for a non-basic reply; those carry
 *                   their own status inside the payload (ADM DEVICE_OPEN_V5, ASM MEM_MAP).
 *   send_raw()      one packet out, no reply slot: used for ASM DATA_WRITE_V2, whose completion
 *                   arrives as an unsolicited WRITE_DONE_V2 event.
 *   write_done_count()  cumulative WRITE_DONE_V2 events (the poll helper for a periodic writer).
 *   read_done_count()   cumulative ASM_DATA_EVENT_READ_DONE_V2 events. The receive callback also
 *                   captures the last 16 of them for the capture side: pop_read_done() takes one,
 *                   drain_read_done() throws the backlog away. The queue drops its oldest entry
 *                   instead of the newest when it overflows.
 *   pump()          one synchronous link service round (IPCC drain + GLINK poll); returns the
 *                   link rc or DaguAudioLinkNotOpen. The 5 ms poll thread does the same thing,
 *                   so a caller that holds its own DMA lock can pace itself with this instead.
 *   set_event_handler()  optional deferred callback for every unsolicited packet (opcode and
 *                   payload snapshot, rsp_buf-sized). It runs from pump()/serviceLink(), never
 *                   from the GLINK receive callback, so the handler may send without deadlocking
 *                   -- except a *synchronous* send issued while one is already waiting, which
 *                   returns DaguAudioLinkBusy instead of recursing. */
typedef VOID (*DaguAudioLinkEventFn)(VOID *context, UINT32 opcode, const UINT8 *payload,
                                    UINT32 length);

/* One ASM_DATA_EVENT_READ_DONE_V2 as it came off the wire (all fields little-endian UINT32).
 * The opcode is 0x00010D9Au, spelled standalone here because DaguQ6Apr.h belongs to another
 * owner in this wave.
 *
 * Field map of struct asm_data_event_read_done_v2 (apr_audio-v2.h:7409, decoded exactly as
 * J716fQ6Apr.c:91-106 does): status/buf_addr_lsw/buf_addr_msw/mem_map_handle/total_size/offset
 * are the mandatory first six words; timestamp_lsw, timestamp_msw and flags follow them; only
 * the newer 44-byte form carries num_frames (+36) and seq_id (+40). On a shorter payload those
 * two are 0 -- they are never a timestamp read at the wrong offset. The timestamps and flags
 * themselves are not kept in this snapshot. */
typedef struct {
    UINT32 status;
    UINT32 buf_addr_lsw;
    UINT32 buf_addr_msw;
    UINT32 mem_map_handle;
    UINT32 total_size;
    UINT32 offset;
    UINT32 num_frames;
    UINT32 seq_id;
} DaguAudioReadDoneEvent;

VOID dagu_audio_link_set_event_handler(DaguAudioLinkEventFn handler, VOID *context);
UINT32 dagu_audio_link_write_done_count(VOID);
UINT32 dagu_audio_link_read_done_count(VOID);
BOOL dagu_audio_link_pop_read_done(DaguAudioReadDoneEvent *out);
VOID dagu_audio_link_drain_read_done(VOID);
INT32 dagu_audio_link_pump(VOID);
INT32 dagu_audio_link_send_raw(const UINT8 *packet, UINTN length, UINT32 timeout_ms);
INT32 dagu_audio_link_send_apr(const UINT8 *packet, UINTN length, UINT32 token,
                               UINT32 timeout_ms, UINT32 *rsp_opcode, UINT32 *rsp_status,
                               UINT8 *rsp_buf, UINTN rsp_cap, UINTN *rsp_len);
#ifdef __cplusplus
}
#endif

#endif /* DAGU_AUDIO_LINK_H */

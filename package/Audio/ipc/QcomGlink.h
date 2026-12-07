/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GLINK over shared memory for dagu (Xiaomi Pad 6, SM8250-AC).
 *
 * This is the native GLINK protocol engine that runs on the pair of SMEM FIFOs the
 * LPASS/ADSP and the APPS share (SMEM items 478/479/480 in DaguAudioBoard.h). It is
 * event driven and allocation free: the owner calls qcom_glink_poll() whenever the ADSP
 * rings the GLINK IPCC doorbell (and after it sent something), every call does a bounded
 * amount of work, and nothing here waits.
 *
 * SMEM layout (4-word descriptor + two FIFO buffers)
 * -------------------------------------------------
 * Item 478 holds four 32-bit indices that both sides read and write in place. The APPS
 * owns the tx head and the rx tail; the ADSP owns the tx tail and the rx head:
 *
 *     word 0  tx_tail   (ADSP consumes our TX FIFO)
 *     word 1  tx_head   (we produce into our TX FIFO)
 *     word 2  rx_tail   (we consume the RX FIFO)
 *     word 3  rx_head   (ADSP produces into the RX FIFO)
 *
 * Item 479 is our TX FIFO buffer, item 480 the RX FIFO buffer. Each FIFO is a byte
 * circular buffer: a message is an 8-byte header plus a payload, padded to 8 bytes. The
 * sender keeps 8 bytes so a full FIFO never looks empty and 16 more for a READ_NOTIF when
 * it runs out of room. qcom_glink_desc_fifos() binds one side of the descriptor to a
 * QcomGlink; the loopback host test binds both sides to the same four words.
 *
 * Channels
 * --------
 * A channel is registered by name with its own receive-intent pool (count buffers of
 * size bytes supplied by the caller: no allocation here). "apr_audio_svc" is the QDSP6
 * APR v2 transport and gets the 512-byte x 8 pool the ADSP grants; qcom_glink_open_apr()
 * does that bookkeeping. Messages arrive through the client's receive callback one
 * complete message at a time; the buffer is only valid for the duration of the call.
 *
 * A send that cannot go out yet (no free remote intent, no FIFO room) returns
 * QcomGlinkAgain and the owner tries again on the next event; an intent is asked for at
 * most once per pending send. A corrupt stream stops the link (QcomGlinkCorrupt) instead
 * of being reinterpreted.
 *
 * No logging, no dynamic memory, no floating point: pure C99, C++17 clean. */
#ifndef QCOM_GLINK_H
#define QCOM_GLINK_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_GLINK_MAX_CHANNELS        6u
#define QCOM_GLINK_MAX_REMOTE_INTENTS  48u  /* the audio DSP offers 24 small intents before a larger one */
#define QCOM_GLINK_MAX_LOCAL_INTENTS   24u
#define QCOM_GLINK_NAME                32u
#define QCOM_GLINK_UNKNOWN_NAMES       96u
#define QCOM_GLINK_FEATURE_INTENT_REUSE 1u
#define QCOM_GLINK_VERSION_1           1u

/* The four-word SMEM descriptor of one APPS<->ADSP GLINK transport (item 478). */
#define QCOM_GLINK_DESC_WORDS          4u
#define QCOM_GLINK_DESC_BYTES          (QCOM_GLINK_DESC_WORDS * 4u)

/* The QDSP6 APR v2 service channel and the intent pool the ADSP expects on it. */
#define QCOM_GLINK_APR_CHANNEL         "apr_audio_svc"
#define QCOM_GLINK_APR_INTENT_BYTES    512u
#define QCOM_GLINK_APR_INTENT_COUNT    8u

enum {
    QCOM_GLINK_VERSION = 0, QCOM_GLINK_VERSION_ACK = 1, QCOM_GLINK_OPEN = 2, QCOM_GLINK_CLOSE = 3, QCOM_GLINK_OPEN_ACK = 4,
    QCOM_GLINK_INTENT = 5, QCOM_GLINK_RX_DONE = 6, QCOM_GLINK_RX_INTENT_REQ = 7, QCOM_GLINK_RX_INTENT_REQ_ACK = 8,
    QCOM_GLINK_TX_DATA = 9, QCOM_GLINK_CLOSE_ACK = 11, QCOM_GLINK_TX_DATA_CONT = 12, QCOM_GLINK_READ_NOTIF = 13,
    QCOM_GLINK_RX_DONE_W_REUSE = 14, QCOM_GLINK_SIGNALS = 15,
};

enum {
    QcomGlinkOk = 0,
    QcomGlinkAgain = -1,    /* not now: no intent or no FIFO room yet */
    QcomGlinkNotOpen = -2,
    QcomGlinkTooBig = -3,
    QcomGlinkFull = -4,     /* no channel slot */
    QcomGlinkCorrupt = -5,  /* the receive FIFO holds something that cannot be a message: the link is stopped */
    QcomGlinkArgument = -6,
};

/* One direction's FIFO in SMEM: indices are byte offsets into data. */
typedef struct {
    volatile UINT32 *head;
    volatile UINT32 *tail;
    volatile UINT8  *data;
    UINT32           length;
} QcomGlinkFifo;

typedef struct QcomGlinkChannel QcomGlinkChannel;

/* A complete message: data stays valid for the duration of the call only. */
typedef VOID (*QcomGlinkStateFn)(VOID *context, QcomGlinkChannel *channel, UINT8 up);
typedef VOID (*QcomGlinkReceiveFn)(VOID *context, QcomGlinkChannel *channel, const UINT8 *data,
                                   UINT32 length);

typedef struct {
    QcomGlinkStateFn   state;
    QcomGlinkReceiveFn receive;
} QcomGlinkClient;

struct QcomGlinkChannel {
    CHAR8   name[QCOM_GLINK_NAME];
    UINT16  lcid, rcid;
    UINT8   used, initiator, open_sent, open_acked, remote_open, up, intent_asked;
    QcomGlinkClient client;
    VOID   *context;
    /* Our receive intents: intent_count buffers of intent_size bytes in storage. */
    UINT8  *storage;
    UINT32  intent_size, intent_count;
    struct { UINT32 fill; UINT8 advertised, busy; } local[QCOM_GLINK_MAX_LOCAL_INTENTS];
    /* The remote's intents we may send into. */
    struct { UINT32 id, size; UINT8 valid, busy; } remote[QCOM_GLINK_MAX_REMOTE_INTENTS];
    /* Per-channel counters for the bring-up report. */
    UINT32  tx_packets, tx_bytes, rx_packets, rx_bytes;
};

typedef struct {
    QcomGlinkFifo tx, rx;
    VOID (*kick)(VOID *context);
    VOID *kick_context;
    UINT32 features;
    UINT8  version_sent, version_acked, broken, kick_pending, notify_sent;
    UINT16 next_lcid;
    QcomGlinkChannel channel[QCOM_GLINK_MAX_CHANNELS];
    /* Link counters for the log. */
    UINT32 rx_messages, tx_messages, rx_data, unknown_opens, dropped;
    CHAR8  last_unknown[QCOM_GLINK_NAME];
    CHAR8  unknown_names[QCOM_GLINK_UNKNOWN_NAMES];
} QcomGlink;

/* The APR channel's intent pool plus the channel it was registered as. Callers keep one
 * of these per link (static or embedded in their own state: it is 4 KiB). */
typedef struct {
    UINT8             intent[QCOM_GLINK_APR_INTENT_BYTES * QCOM_GLINK_APR_INTENT_COUNT];
    QcomGlinkChannel *channel;
} QcomGlinkApr;

/* A snapshot of the link/channel state machine, so the bring-up code can print one line
 * ("apr: up=1 ver=1 open=1/1 tx=3 rx=2 intents=8/8"). */
typedef struct {
    UINT32 version_sent;
    UINT32 version_acked;
    UINT32 local_open;    /* our OPEN has been sent */
    UINT32 open_acked;    /* the remote acknowledged it */
    UINT32 remote_open;   /* the remote has opened its side */
    UINT32 up;            /* data path usable */
    UINT32 tx_packets;
    UINT32 tx_bytes;
    UINT32 rx_packets;
    UINT32 rx_bytes;
    UINT32 local_intents;      /* receive buffers currently advertised */
    UINT32 local_intent_bytes; /* size of one such buffer */
    UINT32 remote_intents;     /* remote intents we may send into */
    UINT32 link_rx_messages;
    UINT32 link_tx_messages;
    UINT32 dropped;
} QcomGlinkStats;

/* Binds one side of the four-word SMEM descriptor to a link. peer = 0 for the APPS side
 * (words 0..3 = our tx tail/head, our rx tail/head), peer = 1 for the remote side of the
 * same descriptor (the loopback test), which sees the two pipes swapped. */
VOID qcom_glink_desc_fifos(volatile UINT32 *desc, UINT8 peer,
                           volatile UINT8 *tx_data, UINT32 tx_bytes,
                           volatile UINT8 *rx_data, UINT32 rx_bytes,
                           QcomGlinkFifo *tx, QcomGlinkFifo *rx);

/* Sets up the link on its FIFOs (rx may have no data yet: the remote makes its FIFO
 * later) and resets the indices we own. */
VOID qcom_glink_init(QcomGlink *g, QcomGlinkFifo tx, QcomGlinkFifo rx,
                     VOID (*kick)(VOID *context), VOID *kick_context);

/* The remote's FIFO once it exists. */
VOID qcom_glink_set_rx(QcomGlink *g, volatile UINT8 *data, UINT32 length);

/* Registers a channel by name with intent_count receive buffers of intent_size bytes in
 * storage. open_now: we send OPEN ourselves; otherwise we answer when the remote opens
 * it. Returns 0 when full or on a bad argument. */
QcomGlinkChannel *qcom_glink_channel(QcomGlink *g, const CHAR8 *name, UINT32 intent_size,
                                     UINT32 intent_count, UINT8 *storage,
                                     const QcomGlinkClient *client, VOID *context,
                                     UINT8 open_now);

/* Registers "apr_audio_svc" with its 512-byte x 8 intent pool (QcomGlinkApr holds the
 * storage). Same open_now semantics as qcom_glink_channel(). */
QcomGlinkChannel *qcom_glink_open_apr(QcomGlink *g, QcomGlinkApr *apr,
                                      const QcomGlinkClient *client, VOID *context,
                                      UINT8 open_now);

/* Sends VERSION (once) and any channel OPEN that is due, then handles every complete
 * message in the receive FIFO. Returns the number of messages handled or a negative
 * QcomGlink error. Rings the remote when anything was written. */
INT32 qcom_glink_poll(QcomGlink *g);

/* Queues one complete message on an open channel (single chunk, up to the remote intent
 * size). QcomGlinkAgain when the owner should retry on the next event. */
INT32 qcom_glink_send(QcomGlink *g, QcomGlinkChannel *channel, const VOID *data,
                      UINT32 length);

/* Snapshot for the bring-up report; c may be 0 for a link-only view. */
VOID qcom_glink_stats(const QcomGlink *g, const QcomGlinkChannel *c, QcomGlinkStats *out);

/* FIFO primitives, exposed for the tests. */
UINT32 qcom_glink_rx_avail(const QcomGlinkFifo *f);
UINT32 qcom_glink_tx_avail(const QcomGlinkFifo *f);

#ifdef __cplusplus
}
#endif
#endif /* QCOM_GLINK_H */

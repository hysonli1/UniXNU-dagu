/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm Message Protocol (QMP) mailbox.
 *
 * A message RAM shared with a remote processor: a link and channel handshake, then one
 * text message at a time ("{class: image, res: load_state, name: <peer>, val: on}").
 * The handshake is a state machine stepped on each doorbell from the peer (or on a timer):
 * qcom_qmp_step() never waits, it returns the state it reached and the owner calls it
 * again when the peer rings or the deadline passes. Ringing the peer is the owner's kick
 * callback.
 *
 * qcom_qmp_probe() reads the descriptor (starting at ram[0], the magic word) without
 * writing anything, for surveys where the remote must not be disturbed. */
#ifndef QCOM_QMP_H
#define QCOM_QMP_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_QMP_MESSAGE       0x64u  /* message bytes the peer takes (zero padded) */
#define QCOM_QMP_MAGIC         0x4d41494cu /* "MAIL" */
#define QCOM_QMP_VERSION       1u
#define QCOM_QMP_UP            0x0000ffffu
#define QCOM_QMP_DESCRIPTOR    0x3cu  /* bytes of descriptor before the first mailbox */

enum {
    QcomQmpIdle = 0,
    QcomQmpLinkWait = 1,
    QcomQmpChannelWait = 2,
    QcomQmpAckWait = 3,
    QcomQmpOpen = 4,
    QcomQmpSending = 5,
    QcomQmpBadDescriptor = -1,
    QcomQmpBusy = -2,
    QcomQmpTooLong = -3,
};

/* Read-only view of the descriptor, filled by qcom_qmp_probe(). */
typedef struct {
    UINT32 magic;
    UINT32 version;
    UINT32 features;
    UINT32 box_offset;   /* our mailbox inside the RAM */
    UINT32 box_size;
    UINT32 link_up;      /* our link is up */
    UINT32 channel_up;   /* our channel is up */
    UINT32 open;         /* the handshake looks complete */
} QcomQmpProbe;

typedef struct {
    volatile UINT32 *ram;
    UINT32 ram_bytes;
    UINT32 box, box_size;
    INT32 state;
    VOID (*kick)(void *context);
    void *context;
} QcomQmp;

/* Reads the descriptor (ram[0] is the magic) without writing anything: 0 when it is
 * usable, QcomQmpBadDescriptor for a malformed magic, version or mailbox geometry. */
INT32 qcom_qmp_probe(const volatile UINT32 *ram, UINT32 ram_bytes, QcomQmpProbe *out);

VOID qcom_qmp_init(QcomQmp *qmp, volatile UINT32 *ram, UINT32 ram_bytes,
                   VOID (*kick)(void *context), void *context);
/* Advances the handshake or finishes the pending send; returns the state reached. */
INT32 qcom_qmp_step(QcomQmp *qmp);
/* Puts a message in the mailbox once the channel is open (QcomQmpSending), else
 * QcomQmpBusy. */
INT32 qcom_qmp_send(QcomQmp *qmp, const CHAR8 *text);
/* Gives up a send the AOP did not take before the owner's deadline; the mailbox clears. */
VOID qcom_qmp_abandon(QcomQmp *qmp);

/* True when the state is a usable, open channel. */
static inline BOOL qcom_qmp_is_open(const QcomQmp *qmp)
{
    return qmp != 0 && qmp->state == QcomQmpOpen;
}

#define QCOM_QMP_TIMEOUT       (-110)

typedef struct {
    VOID (*kick)(void *context);
    VOID (*poll)(void *context);       /* optional: e.g. drain IPCC doorbells */
    UINT32 (*now_ms)(void *context);   /* monotonic millisecond clock */
    VOID (*sleep_ms)(void *context, UINT32 ms);
    void *context;
    UINT32 open_timeout_ms;
    UINT32 send_timeout_ms;
    BOOL skip_if_open;                 /* adopt read-only & skip send if already open */
} QcomQmpSendOpts;

/* Opens or adopts the AOSS QMP mailbox and sends `text` (unless `opts->skip_if_open` is set
 * and the channel is already open, in which case `*was_open_out` is set to 1 and 0 is returned
 * without disturbing the mailbox). Returns 0 on success, QCOM_QMP_TIMEOUT on deadline, or a
 * negative QcomQmp* status. */
INT32 qcom_qmp_send_blocking(volatile UINT32 *ram, UINT32 ram_bytes, const CHAR8 *text,
                             const QcomQmpSendOpts *opts, BOOL *was_open_out,
                             UINT32 *magic_out);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_QMP_H */

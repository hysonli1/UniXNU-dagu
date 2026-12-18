/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomQmp.h"

/* Descriptor words, at byte offset / 4: magic, version, features; the peer's link state,
 * its ack, channel state, its ack; our mailbox size and offset; then the same six for our
 * side. */
#define QCOM_QMP_D_MAGIC        0u
#define QCOM_QMP_D_VERSION      1u
#define QCOM_QMP_D_FEATURES     2u
#define QCOM_QMP_D_UCORE_LINK   3u
#define QCOM_QMP_D_UCORE_ACK    4u
#define QCOM_QMP_D_UCORE_CH     5u
#define QCOM_QMP_D_UCORE_CH_ACK 6u
#define QCOM_QMP_D_MCORE_LINK   9u
#define QCOM_QMP_D_MCORE_ACK    10u
#define QCOM_QMP_D_MCORE_CH     11u
#define QCOM_QMP_D_MCORE_CH_ACK 12u
#define QCOM_QMP_D_MCORE_SIZE   13u
#define QCOM_QMP_D_MCORE_OFFSET 14u

static VOID qmp_barrier(VOID)
{
#if defined(__aarch64__) && defined(KERNEL)
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

static VOID qmp_kick(QcomQmp *qmp)
{
    qmp_barrier();
    if (qmp->kick) {
        qmp->kick(qmp->context);
    }
}

INT32 qcom_qmp_probe(const volatile UINT32 *ram, UINT32 ram_bytes, QcomQmpProbe *out)
{
    UINT32 box, size;

    if (!ram || !out || ram_bytes < QCOM_QMP_MESSAGE + 16u) {
        return QcomQmpBadDescriptor;
    }
    box = ram[QCOM_QMP_D_MCORE_OFFSET];
    size = ram[QCOM_QMP_D_MCORE_SIZE];
    if (ram[QCOM_QMP_D_MAGIC] != QCOM_QMP_MAGIC || ram[QCOM_QMP_D_VERSION] != QCOM_QMP_VERSION) {
        return QcomQmpBadDescriptor;
    }
    if ((box & 3u) != 0u || box < QCOM_QMP_DESCRIPTOR || box > ram_bytes ||
        size < QCOM_QMP_MESSAGE + 4u || size > ram_bytes - box) {
        return QcomQmpBadDescriptor;
    }
    out->magic = ram[QCOM_QMP_D_MAGIC];
    out->version = ram[QCOM_QMP_D_VERSION];
    out->features = ram[QCOM_QMP_D_FEATURES];
    out->box_offset = box;
    out->box_size = size;
    out->link_up = ram[QCOM_QMP_D_MCORE_LINK];
    out->channel_up = ram[QCOM_QMP_D_MCORE_CH];
    out->open = (ram[QCOM_QMP_D_MCORE_LINK] == QCOM_QMP_UP &&
                 ram[QCOM_QMP_D_MCORE_ACK] == QCOM_QMP_UP &&
                 ram[QCOM_QMP_D_MCORE_CH] == QCOM_QMP_UP &&
                 ram[QCOM_QMP_D_UCORE_CH] == QCOM_QMP_UP &&
                 ram[QCOM_QMP_D_MCORE_CH_ACK] == QCOM_QMP_UP) ? 1u : 0u;
    return 0;
}

VOID qcom_qmp_init(QcomQmp *qmp, volatile UINT32 *ram, UINT32 ram_bytes,
                   VOID (*kick)(void *context), void *context)
{
    if (!qmp) {
        return;
    }
    qmp->ram = ram;
    qmp->ram_bytes = ram_bytes;
    qmp->box = 0u;
    qmp->box_size = 0u;
    qmp->state = QcomQmpIdle;
    qmp->kick = kick;
    qmp->context = context;
}

INT32 qcom_qmp_step(QcomQmp *qmp)
{
    volatile UINT32 *ram;
    UINT32 guard;

    if (!qmp || !qmp->ram) {
        return QcomQmpBadDescriptor;
    }
    ram = qmp->ram;
    for (guard = 0; guard < 8u; ++guard) {
        switch (qmp->state) {
        case QcomQmpIdle: {
            UINT32 box, size;

            if (ram[QCOM_QMP_D_MAGIC] != QCOM_QMP_MAGIC ||
                ram[QCOM_QMP_D_VERSION] != QCOM_QMP_VERSION) {
                qmp->state = QcomQmpBadDescriptor;
                return qmp->state;
            }
            box = ram[QCOM_QMP_D_MCORE_OFFSET];
            size = ram[QCOM_QMP_D_MCORE_SIZE];
            if ((box & 3u) != 0u || box < QCOM_QMP_DESCRIPTOR || box > qmp->ram_bytes ||
                size < QCOM_QMP_MESSAGE + 4u || size > qmp->ram_bytes - box) {
                qmp->state = QcomQmpBadDescriptor;
                return qmp->state;
            }
            qmp->box = box;
            qmp->box_size = size;
            /* A channel a boot stage left open is used as it is. */
            if (ram[QCOM_QMP_D_MCORE_LINK] == QCOM_QMP_UP &&
                ram[QCOM_QMP_D_MCORE_ACK] == QCOM_QMP_UP &&
                ram[QCOM_QMP_D_MCORE_CH] == QCOM_QMP_UP &&
                ram[QCOM_QMP_D_UCORE_CH] == QCOM_QMP_UP &&
                ram[QCOM_QMP_D_MCORE_CH_ACK] == QCOM_QMP_UP) {
                qmp->state = QcomQmpOpen;
                return qmp->state;
            }
            ram[QCOM_QMP_D_UCORE_ACK] = ram[QCOM_QMP_D_UCORE_LINK];
            ram[QCOM_QMP_D_MCORE_LINK] = QCOM_QMP_UP;
            qmp_kick(qmp);
            qmp->state = QcomQmpLinkWait;
            break;
        }
        case QcomQmpLinkWait:
            if (ram[QCOM_QMP_D_MCORE_ACK] != QCOM_QMP_UP) {
                return qmp->state;
            }
            ram[QCOM_QMP_D_MCORE_CH] = QCOM_QMP_UP;
            qmp_kick(qmp);
            qmp->state = QcomQmpChannelWait;
            break;
        case QcomQmpChannelWait:
            if (ram[QCOM_QMP_D_UCORE_CH] != QCOM_QMP_UP) {
                return qmp->state;
            }
            ram[QCOM_QMP_D_UCORE_CH_ACK] = QCOM_QMP_UP;
            qmp_kick(qmp);
            qmp->state = QcomQmpAckWait;
            break;
        case QcomQmpAckWait:
            if (ram[QCOM_QMP_D_MCORE_CH_ACK] != QCOM_QMP_UP) {
                return qmp->state;
            }
            qmp->state = QcomQmpOpen;
            return qmp->state;
        case QcomQmpSending:
            if (ram[qmp->box / 4u] != 0u) {
                return qmp->state;
            }
            qmp->state = QcomQmpOpen;
            return qmp->state;
        default:
            return qmp->state;
        }
    }
    return qmp->state;
}

INT32 qcom_qmp_send(QcomQmp *qmp, const CHAR8 *text)
{
    UINT32 words[QCOM_QMP_MESSAGE / 4u];
    UINT32 i, n;

    if (!qmp || !qmp->ram || !text) {
        return QcomQmpBusy;
    }
    if (qmp->state != QcomQmpOpen) {
        return QcomQmpBusy;
    }
    n = 0;
    while (text[n]) {
        if (n >= QCOM_QMP_MESSAGE - 1u) {
            return QcomQmpTooLong;
        }
        ++n;
    }
    for (i = 0; i < QCOM_QMP_MESSAGE / 4u; ++i) {
        words[i] = 0u;
    }
    for (i = 0; i < n; ++i) {
        words[i / 4u] |= (UINT32)(UINT8)text[i] << (8u * (i % 4u));
    }
    if (qmp->ram[qmp->box / 4u] != 0u) {
        return QcomQmpBusy;
    }
    for (i = 0; i < QCOM_QMP_MESSAGE / 4u; ++i) {
        qmp->ram[qmp->box / 4u + 1u + i] = words[i];
    }
    qmp_barrier();
    qmp->ram[qmp->box / 4u] = QCOM_QMP_MESSAGE;
    qmp_kick(qmp);
    qmp->state = QcomQmpSending;
    return qmp->state;
}

VOID qcom_qmp_abandon(QcomQmp *qmp)
{
    if (!qmp || !qmp->ram || qmp->state != QcomQmpSending) {
        return;
    }
    qmp->ram[qmp->box / 4u] = 0u;
    qmp_barrier();
    qmp->state = QcomQmpOpen;
}

INT32 qcom_qmp_send_blocking(volatile UINT32 *ram, UINT32 ram_bytes, const CHAR8 *text,
                             const QcomQmpSendOpts *opts, BOOL *was_open_out,
                             UINT32 *magic_out)
{
    QcomQmp qmp;
    QcomQmpProbe probe;
    UINT32 started;
    INT32 state;
    INT32 send_rc;

    if (was_open_out) *was_open_out = 0;
    if (magic_out) *magic_out = 0u;
    if (!ram || !opts || !opts->now_ms || !text) {
        return QcomQmpBadDescriptor;
    }

    if (qcom_qmp_probe(ram, ram_bytes, &probe) == 0 && probe.open != 0u) {
        if (was_open_out) *was_open_out = 1;
        if (magic_out) *magic_out = probe.magic;
        if (opts->skip_if_open) {
            return 0;
        }
    }

    qcom_qmp_init(&qmp, ram, ram_bytes, opts->kick, opts->context);
    started = opts->now_ms(opts->context);
    for (;;) {
        if (opts->poll) {
            opts->poll(opts->context);
        }
        state = qcom_qmp_step(&qmp);
        if (state == QcomQmpOpen) {
            break;
        }
        if (state < 0) {
            return state;
        }
        if ((UINT32)(opts->now_ms(opts->context) - started) >= opts->open_timeout_ms) {
            return QCOM_QMP_TIMEOUT;
        }
        if (opts->sleep_ms) {
            opts->sleep_ms(opts->context, 2u);
        }
    }
    if (magic_out) {
        *magic_out = ram[QCOM_QMP_D_MAGIC];
    }

    send_rc = qcom_qmp_send(&qmp, text);
    if (send_rc != QcomQmpSending) {
        return send_rc;
    }

    started = opts->now_ms(opts->context);
    for (;;) {
        if (opts->poll) {
            opts->poll(opts->context);
        }
        state = qcom_qmp_step(&qmp);
        if (state == QcomQmpOpen) {
            return 0;
        }
        if (state < 0) {
            return state;
        }
        if ((UINT32)(opts->now_ms(opts->context) - started) >= opts->send_timeout_ms) {
            qcom_qmp_abandon(&qmp);
            return QCOM_QMP_TIMEOUT;
        }
        if (opts->sleep_ms) {
            opts->sleep_ms(opts->context, 2u);
        }
    }
}

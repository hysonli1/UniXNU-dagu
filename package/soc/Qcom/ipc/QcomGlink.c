/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GLINK over shared memory: protocol engine (see QcomGlink.h).
 *
 * The wire protocol - VERSION/VERSION_ACK, OPEN/OPEN_ACK, CLOSE/CLOSE_ACK, INTENT,
 * RX_INTENT_REQ(_ACK), TX_DATA/TX_DATA_CONT, RX_DONE(_W_REUSE), READ_NOTIF - is the
 * Qualcomm one; this file is the portable engine only (project types, no logging, no
 * allocation, no client protocol knowledge). */
#include "QcomGlink.h"

/* The sender keeps 8 bytes so a full FIFO never looks empty, and 16 more for a READ_NOTIF
 * when it runs out of room. */
#define GLINK_FULL_RESERVE    8u
#define GLINK_BLOCKED_RESERVE 16u

static VOID glink_barrier(VOID)
{
#if defined(__aarch64__) || defined(__arm__)
    __asm__ volatile("dmb osh" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

static UINT32 align8(UINT32 v) { return (v + 7u) & ~7u; }

static UINT32 le32(const UINT8 *p)
{
    return (UINT32)p[0] | (UINT32)p[1] << 8 | (UINT32)p[2] << 16 | (UINT32)p[3] << 24;
}

static VOID put16(UINT8 *p, UINT16 v)
{
    p[0] = (UINT8)(v & 0xffu);
    p[1] = (UINT8)(v >> 8);
}

static VOID put32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)(v & 0xffu);
    p[1] = (UINT8)((v >> 8) & 0xffu);
    p[2] = (UINT8)((v >> 16) & 0xffu);
    p[3] = (UINT8)(v >> 24);
}

static VOID zero_bytes(VOID *p, UINTN bytes)
{
    UINT8 *b = (UINT8 *)p;
    UINTN i;
    for (i = 0; i < bytes; ++i) b[i] = 0;
}

/* TRUE when both NUL-terminated names are identical, bounded by QCOM_GLINK_NAME. */
static UINT8 name_same(const CHAR8 *a, const CHAR8 *b)
{
    UINT32 i;
    for (i = 0; i < QCOM_GLINK_NAME; ++i) {
        if (a[i] != b[i]) return 0u;
        if (a[i] == 0) return 1u;
    }
    return 1u;
}

static UINT32 name_length(const CHAR8 *s)
{
    UINT32 n = 0;
    while (n < QCOM_GLINK_NAME - 1u && s[n] != 0) ++n;
    return n;
}

VOID qcom_glink_desc_fifos(volatile UINT32 *desc, UINT8 peer,
                           volatile UINT8 *tx_data, UINT32 tx_bytes,
                           volatile UINT8 *rx_data, UINT32 rx_bytes,
                           QcomGlinkFifo *tx, QcomGlinkFifo *rx)
{
    if (!desc || !tx || !rx) return;
    if (peer) {
        /* The remote writes our RX FIFO and reads our TX FIFO: the two pipes swap. */
        tx->head = &desc[3];
        tx->tail = &desc[2];
        tx->data = tx_data;
        tx->length = tx_bytes;
        rx->head = &desc[1];
        rx->tail = &desc[0];
        rx->data = rx_data;
        rx->length = rx_bytes;
    } else {
        tx->head = &desc[1];
        tx->tail = &desc[0];
        tx->data = tx_data;
        tx->length = tx_bytes;
        rx->head = &desc[3];
        rx->tail = &desc[2];
        rx->data = rx_data;
        rx->length = rx_bytes;
    }
}

UINT32 qcom_glink_rx_avail(const QcomGlinkFifo *f)
{
    UINT32 head, tail;
    if (!f || !f->data || !f->length || !f->head || !f->tail) return 0;
    head = *f->head;
    tail = *f->tail;
    if (head >= f->length || tail >= f->length) return 0;
    return head >= tail ? head - tail : f->length - tail + head;
}

UINT32 qcom_glink_tx_avail(const QcomGlinkFifo *f)
{
    UINT32 head, tail, avail;
    if (!f || !f->data || !f->length || !f->head || !f->tail) return 0;
    head = *f->head;
    tail = *f->tail;
    if (head >= f->length || tail >= f->length) return 0;
    avail = tail <= head ? f->length - head + tail : tail - head;
    return avail < GLINK_FULL_RESERVE + GLINK_BLOCKED_RESERVE
               ? 0
               : avail - GLINK_FULL_RESERVE - GLINK_BLOCKED_RESERVE;
}

static VOID rx_peek(const QcomGlinkFifo *f, UINT32 offset, UINT8 *to, UINT32 count)
{
    UINT32 at = *f->tail + offset;
    UINT32 i;
    if (at >= f->length) at -= f->length;
    for (i = 0; i < count; ++i) {
        to[i] = f->data[at];
        if (++at == f->length) at = 0;
    }
}

static VOID rx_advance(QcomGlinkFifo *f, UINT32 count)
{
    UINT32 tail = *f->tail + count;
    if (tail >= f->length) tail -= f->length;
    glink_barrier();
    *f->tail = tail;
}

/* Writes header and payload as one message (padded to 8 bytes); the caller checked the
 * room. */
static VOID tx_write(QcomGlink *g, const UINT8 *header, UINT32 header_length,
                     const UINT8 *data, UINT32 data_length)
{
    QcomGlinkFifo *f = &g->tx;
    UINT32 head = *f->head;
    UINT32 i;
    for (i = 0; i < header_length; ++i) {
        f->data[head] = header[i];
        if (++head == f->length) head = 0;
    }
    for (i = 0; i < data_length; ++i) {
        f->data[head] = data[i];
        if (++head == f->length) head = 0;
    }
    head = align8(head);
    if (head >= f->length) head -= f->length;
    glink_barrier();
    *f->head = head;
    g->tx_messages++;
    g->kick_pending = 1;
}

static INT32 tx(QcomGlink *g, const UINT8 *header, UINT32 header_length,
                const UINT8 *data, UINT32 data_length)
{
    UINT32 total = header_length + data_length;
    if (total < header_length) return QcomGlinkArgument;
    if (align8(total) > qcom_glink_tx_avail(&g->tx)) return QcomGlinkAgain;
    tx_write(g, header, header_length, data, data_length);
    return QcomGlinkOk;
}

static INT32 command(QcomGlink *g, UINT16 cmd, UINT16 param1, UINT32 param2)
{
    UINT8 m[8];
    put16(m + 0, cmd);
    put16(m + 2, param1);
    put32(m + 4, param2);
    return tx(g, m, 8, 0, 0);
}

VOID qcom_glink_init(QcomGlink *g, QcomGlinkFifo txf, QcomGlinkFifo rxf,
                     VOID (*kick)(VOID *context), VOID *kick_context)
{
    if (!g) return;
    zero_bytes(g, sizeof *g);
    g->tx = txf;
    g->rx = rxf;
    g->kick = kick;
    g->kick_context = kick_context;
    g->features = QCOM_GLINK_FEATURE_INTENT_REUSE;
    g->next_lcid = 1;
    if (g->tx.head) *g->tx.head = 0;
    if (g->rx.tail) *g->rx.tail = 0;
    glink_barrier();
}

VOID qcom_glink_set_rx(QcomGlink *g, volatile UINT8 *data, UINT32 length)
{
    if (!g) return;
    g->rx.data = data;
    g->rx.length = length;
}

QcomGlinkChannel *qcom_glink_channel(QcomGlink *g, const CHAR8 *name, UINT32 intent_size,
                                    UINT32 intent_count, UINT8 *storage,
                                    const QcomGlinkClient *client, VOID *context,
                                    UINT8 open_now)
{
    UINT32 i, b, n;
    if (!g || !name || !client || intent_count > QCOM_GLINK_MAX_LOCAL_INTENTS)
        return 0;
    if (intent_count != 0u && (!storage || intent_size == 0u)) return 0;
    for (i = 0; i < QCOM_GLINK_MAX_CHANNELS; ++i) {
        QcomGlinkChannel *c = &g->channel[i];
        if (c->used) continue;
        zero_bytes(c, sizeof *c);
        n = name_length(name);
        for (b = 0; b < n; ++b) c->name[b] = name[b];
        c->used = 1;
        c->lcid = g->next_lcid++;
        c->client = *client;
        c->context = context;
        c->storage = storage;
        c->intent_size = intent_size;
        c->intent_count = intent_count;
        c->initiator = open_now ? 1u : 0u;
        c->open_sent = open_now ? 0u : 2u; /* 2: wait for the remote's OPEN */
        /* The peer opens its channels as soon as VERSION_ACK lands, which on this board is
         * before the owner has registered them (SLPI broadcasts "IPCRTR" *and*
         * "fastrpcglink-apps-dsp" in the same burst). Such an OPEN is parked in
         * pending_remote[] with its rcid; claim it here so the channel becomes usable, and
         * leave the OPEN_ACK for progress() -- this runs inside registration, not a poll. */
        for (b = 0; b < QCOM_GLINK_MAX_PENDING_REMOTE; ++b) {
            if (!g->pending_remote[b].valid) continue;
            if (!name_same(g->pending_remote[b].name, c->name)) continue;
            c->rcid = g->pending_remote[b].rcid;
            c->remote_open = 1;
            c->remote_ack_pending = 1;
            g->pending_remote[b].valid = 0;
            break;
        }
        return c;
    }
    return 0;
}

static QcomGlinkChannel *by_lcid(QcomGlink *g, UINT32 lcid)
{
    UINT32 i;
    for (i = 0; i < QCOM_GLINK_MAX_CHANNELS; ++i)
        if (g->channel[i].used && (UINT32)g->channel[i].lcid == lcid) return &g->channel[i];
    return 0;
}

static QcomGlinkChannel *by_rcid(QcomGlink *g, UINT32 rcid)
{
    UINT32 i;
    for (i = 0; i < QCOM_GLINK_MAX_CHANNELS; ++i)
        if (g->channel[i].used && g->channel[i].remote_open &&
            (UINT32)g->channel[i].rcid == rcid)
            return &g->channel[i];
    return 0;
}

static INT32 send_open(QcomGlink *g, QcomGlinkChannel *c)
{
    UINT8 m[8];
    UINT32 n = name_length(c->name) + 1u;
    put16(m + 0, (UINT16)QCOM_GLINK_OPEN);
    put16(m + 2, c->lcid);
    put32(m + 4, n);
    if (align8(8u + n) > qcom_glink_tx_avail(&g->tx)) return QcomGlinkAgain;
    tx_write(g, m, 8, (const UINT8 *)c->name, n);
    c->open_sent = 1;
    return QcomGlinkOk;
}

static INT32 advertise(QcomGlink *g, QcomGlinkChannel *c, UINT32 index)
{
    UINT8 m[16];
    INT32 rc;
    put16(m + 0, (UINT16)QCOM_GLINK_INTENT);
    put16(m + 2, c->lcid);
    put32(m + 4, 1u);
    put32(m + 8, c->intent_size);
    put32(m + 12, index + 1u);
    rc = tx(g, m, 16, 0, 0);
    if (rc == QcomGlinkOk) {
        c->local[index].advertised = 1;
        c->local[index].fill = 0;
    }
    return rc;
}

static VOID reset_channel(QcomGlinkChannel *c)
{
    UINT32 i;
    c->open_acked = 0;
    c->remote_open = 0;
    c->remote_ack_pending = 0;
    c->up = 0;
    c->intent_asked = 0;
    c->open_sent = c->initiator ? 0u : 2u;
    for (i = 0; i < QCOM_GLINK_MAX_LOCAL_INTENTS; ++i) {
        c->local[i].advertised = 0;
        c->local[i].busy = 0;
        c->local[i].fill = 0;
    }
    for (i = 0; i < QCOM_GLINK_MAX_REMOTE_INTENTS; ++i) c->remote[i].valid = 0;
}

/* Channel bring-up and our intents: whatever is due and fits in the FIFO now. */
static VOID progress(QcomGlink *g)
{
    UINT32 i, k;
    if (!g->version_sent) {
        if (command(g, (UINT16)QCOM_GLINK_VERSION, QCOM_GLINK_VERSION_1, g->features) != QcomGlinkOk)
            return;
        g->version_sent = 1;
    }
    if (!g->version_acked) return;
    for (i = 0; i < QCOM_GLINK_MAX_CHANNELS; ++i) {
        QcomGlinkChannel *c = &g->channel[i];
        if (!c->used) continue;
        /* A channel claimed from pending_remote[] owes the peer the OPEN_ACK it never sent
         * (the OPEN was dropped while the channel did not exist). Retry next poll if the FIFO
         * is full, and keep `up` closed until it landed. */
        if (c->remote_ack_pending) {
            if (command(g, (UINT16)QCOM_GLINK_OPEN_ACK, c->rcid, 0) != QcomGlinkOk) return;
            c->remote_ack_pending = 0;
        }
        if (c->open_sent == 0u || (c->open_sent == 2u && c->remote_open)) {
            if (send_open(g, c) != QcomGlinkOk) return;
        }
        if (c->open_sent == 1u && c->open_acked && c->remote_open && !c->remote_ack_pending &&
            !c->up) {
            for (k = 0; k < c->intent_count; ++k)
                if (!c->local[k].advertised && advertise(g, c, k) != QcomGlinkOk) return;
            c->up = 1;
            if (c->client.state) c->client.state(c->context, c, 1);
        }
        if (c->up)
            for (k = 0; k < c->intent_count; ++k)
                if (!c->local[k].advertised && !c->local[k].busy &&
                    advertise(g, c, k) != QcomGlinkOk)
                    return;
    }
}

/* One TX_DATA/TX_DATA_CONT chunk at the FIFO tail: 1 handled, 0 incomplete, negative on
 * a broken stream. */
static INT32 handle_data(QcomGlink *g, UINT16 cmd, UINT32 rcid, UINT32 liid, UINT32 avail)
{
    UINT8 h[16];
    UINT32 chunk, left, index, fill;
    QcomGlinkChannel *c;
    if (avail < 16u) return 0;
    rx_peek(&g->rx, 0, h, 16);
    chunk = le32(h + 8);
    left = le32(h + 12);
    if (chunk > g->rx.length || align8(16u + chunk) < chunk) return QcomGlinkCorrupt;
    if (avail < 16u + chunk) return 0; /* not all there yet */
    c = by_rcid(g, rcid);
    index = liid - 1u;
    if (!c || liid == 0u || index >= c->intent_count || !c->local[index].advertised) {
        g->dropped++;
    } else {
        fill = (cmd == (UINT16)QCOM_GLINK_TX_DATA) ? 0u : c->local[index].fill;
        if ((UINT64)fill + chunk + left > c->intent_size) {
            g->dropped++;
            fill = 0;
        } else {
            rx_peek(&g->rx, 16, c->storage + (UINTN)index * c->intent_size + fill, chunk);
            fill += chunk;
            if (left == 0u) {
                const UINT8 reuse = (g->features & QCOM_GLINK_FEATURE_INTENT_REUSE) != 0u;
                c->local[index].busy = 1;
                g->rx_data++;
                c->rx_packets++;
                c->rx_bytes += fill;
                if (c->client.receive)
                    c->client.receive(c->context, c, c->storage + (UINTN)index * c->intent_size, fill);
                c->local[index].busy = 0;
                fill = 0;
                /* The intent is ours again once the remote knows it is done; with reuse it
                 * stays advertised. */
                if (command(g, (UINT16)(reuse ? QCOM_GLINK_RX_DONE_W_REUSE : QCOM_GLINK_RX_DONE),
                            c->lcid, liid) == QcomGlinkOk && !reuse)
                    c->local[index].advertised = 0;
            }
        }
        c->local[index].fill = fill;
    }
    rx_advance(&g->rx, align8(16u + chunk));
    return 1;
}

/* Adds name to the list of opens nobody serves unless it is there already or does not
 * fit. */
static VOID note_unknown(QcomGlink *g, const CHAR8 *name)
{
    CHAR8 *list = g->unknown_names;
    const UINT32 cap = QCOM_GLINK_UNKNOWN_NAMES;
    UINT32 n = 0, used = 0, at;
    while (n < QCOM_GLINK_NAME && name[n] != 0) ++n;
    while (used < cap && list[used] != 0) ++used;
    for (at = 0; at < used;) {
        UINT32 end = at, b;
        UINT8 same;
        while (end < used && list[end] != ' ') ++end;
        same = (end - at == n) ? 1u : 0u;
        for (b = 0; same && b < n; ++b) same = (list[at + b] == name[b]) ? 1u : 0u;
        if (same) return;
        at = end + 1u;
    }
    if (n == 0u || used + (used != 0u ? 1u : 0u) + n + 1u > cap) return;
    if (used != 0u) list[used++] = ' ';
    for (at = 0; at < n; ++at) list[used++] = name[at];
    list[used] = 0;
}

/* One message at the FIFO tail: 1 handled, 0 incomplete (wait for more), negative on a
 * broken stream. */
static INT32 receive_one(QcomGlink *g)
{
    const UINT32 avail = qcom_glink_rx_avail(&g->rx);
    UINT8 m[8];
    UINT16 cmd, param1;
    UINT32 param2, i;
    QcomGlinkChannel *c;
    if (avail < 8u) return 0;
    rx_peek(&g->rx, 0, m, 8);
    cmd = (UINT16)((UINT16)m[0] | (UINT16)((UINT16)m[1] << 8));
    param1 = (UINT16)((UINT16)m[2] | (UINT16)((UINT16)m[3] << 8));
    param2 = le32(m + 4);
    switch (cmd) {
    case QCOM_GLINK_VERSION:
        if ((UINT32)param1 == QCOM_GLINK_VERSION_1) g->features &= param2;
        if (param1 != 0u &&
            command(g, (UINT16)QCOM_GLINK_VERSION_ACK, QCOM_GLINK_VERSION_1, g->features) != QcomGlinkOk)
            return 0;
        g->version_acked = ((UINT32)param1 == QCOM_GLINK_VERSION_1) ? 1u : 0u;
        break;
    case QCOM_GLINK_VERSION_ACK:
        if ((UINT32)param1 == QCOM_GLINK_VERSION_1 && param2 != g->features) {
            g->features &= param2;
            if (command(g, (UINT16)QCOM_GLINK_VERSION, QCOM_GLINK_VERSION_1, g->features) != QcomGlinkOk)
                return 0;
        }
        g->version_acked = ((UINT32)param1 == QCOM_GLINK_VERSION_1) ? 1u : 0u;
        break;
    case QCOM_GLINK_OPEN: {
        const UINT32 n = param2 & 0xffffu;
        CHAR8 name[QCOM_GLINK_NAME];
        UINT32 b;
        if (n > g->rx.length || n == 0u) return QcomGlinkCorrupt;
        if (avail < 8u + n) return 0;
        zero_bytes(name, sizeof name);
        rx_peek(&g->rx, 8, (UINT8 *)name, n < QCOM_GLINK_NAME ? n : QCOM_GLINK_NAME - 1u);
        name[QCOM_GLINK_NAME - 1u] = 0;
        c = 0;
        for (i = 0; i < QCOM_GLINK_MAX_CHANNELS && !c; ++i) {
            QcomGlinkChannel *k = &g->channel[i];
            UINT8 same = k->used;
            for (b = 0; same && b < QCOM_GLINK_NAME; ++b) {
                if (k->name[b] != name[b]) same = 0;
                if (name[b] == 0) break;
            }
            if (same) c = k;
        }
        if (!c) {
            UINT32 slot = QCOM_GLINK_MAX_PENDING_REMOTE;
            g->unknown_opens++;
            for (b = 0; b < QCOM_GLINK_NAME; ++b) g->last_unknown[b] = name[b];
            note_unknown(g, name);
            /* Park the rcid. The peer sends its OPEN exactly once per channel -- a dropped one
             * is never repeated -- so without this the channel could never come up later (that
             * is what kept "fastrpcglink-apps-dsp" at up=0 and starved the sensor PD's
             * listener). A repeat for the same name only refreshes the rcid. No OPEN_ACK here:
             * the acknowledgement belongs to the moment the owner claims the channel, exactly
             * like qcom_glink_rx_open() in drivers/rpmsg/qcom_glink_native.c. */
            for (i = 0; i < QCOM_GLINK_MAX_PENDING_REMOTE; ++i) {
                if (g->pending_remote[i].valid &&
                    name_same(g->pending_remote[i].name, name)) { slot = i; break; }
                if (!g->pending_remote[i].valid && slot == QCOM_GLINK_MAX_PENDING_REMOTE)
                    slot = i;
            }
            if (slot < QCOM_GLINK_MAX_PENDING_REMOTE) {
                for (b = 0; b < QCOM_GLINK_NAME; ++b)
                    g->pending_remote[slot].name[b] = name[b];
                g->pending_remote[slot].rcid = param1;
                g->pending_remote[slot].valid = 1;
            }
        } else {
            if (c->remote_open && c->up && c->client.state) c->client.state(c->context, c, 0);
            if (c->remote_open) reset_channel(c);
            if (command(g, (UINT16)QCOM_GLINK_OPEN_ACK, param1, 0) != QcomGlinkOk) return 0;
            c->rcid = param1;
            c->remote_open = 1;
        }
        rx_advance(&g->rx, align8(8u + n));
        g->rx_messages++;
        return 1;
    }
    case QCOM_GLINK_OPEN_ACK:
        c = by_lcid(g, param1);
        if (c && c->open_sent == 1u) c->open_acked = 1;
        break;
    case QCOM_GLINK_CLOSE:
        if (command(g, (UINT16)QCOM_GLINK_CLOSE_ACK, param1, 0) != QcomGlinkOk) return 0;
        c = by_rcid(g, param1);
        if (c) {
            const UINT8 was = c->up;
            if (c->open_sent == 1u &&
                command(g, (UINT16)QCOM_GLINK_CLOSE, c->lcid, 0) != QcomGlinkOk)
                return 0;
            reset_channel(c);
            if (was && c->client.state) c->client.state(c->context, c, 0);
        } else {
            /* A parked OPEN the owner never claimed was withdrawn: retire it so a later
             * registration cannot pick up a dead rcid. */
            for (i = 0; i < QCOM_GLINK_MAX_PENDING_REMOTE; ++i)
                if (g->pending_remote[i].valid &&
                    (UINT32)g->pending_remote[i].rcid == param1)
                    g->pending_remote[i].valid = 0;
        }
        break;
    case QCOM_GLINK_CLOSE_ACK:
        break;
    case QCOM_GLINK_INTENT: {
        UINT32 bytes;
        if (param2 > (g->rx.length - 8u) / 8u) return QcomGlinkCorrupt;
        bytes = 8u + 8u * param2;
        if (avail < bytes) return 0;
        c = by_rcid(g, param1);
        for (i = 0; i < param2; ++i) {
            UINT8 pair[8];
            UINT32 k, slot = QCOM_GLINK_MAX_REMOTE_INTENTS;
            rx_peek(&g->rx, 8u + 8u * i, pair, 8);
            if (!c) continue;
            for (k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; ++k)
                if (!c->remote[k].valid) { slot = k; break; }
            /* Full: a larger intent (the one a send asked for) replaces the smallest idle
             * one, so it is never lost. */
            if (slot == QCOM_GLINK_MAX_REMOTE_INTENTS)
                for (k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; ++k)
                    if (!c->remote[k].busy && c->remote[k].size < le32(pair) &&
                        (slot == QCOM_GLINK_MAX_REMOTE_INTENTS ||
                         c->remote[k].size < c->remote[slot].size))
                        slot = k;
            if (slot == QCOM_GLINK_MAX_REMOTE_INTENTS) { g->dropped++; continue; }
            c->remote[slot].size = le32(pair);
            c->remote[slot].id = le32(pair + 4);
            c->remote[slot].valid = 1;
            c->remote[slot].busy = 0;
        }
        if (c) c->intent_asked = 0;
        rx_advance(&g->rx, align8(bytes));
        g->rx_messages++;
        return 1;
    }
    case QCOM_GLINK_RX_DONE:
    case QCOM_GLINK_RX_DONE_W_REUSE:
        c = by_rcid(g, param1);
        if (c)
            for (i = 0; i < QCOM_GLINK_MAX_REMOTE_INTENTS; ++i)
                if (c->remote[i].valid && c->remote[i].id == param2) {
                    c->remote[i].busy = 0;
                    if (cmd == (UINT16)QCOM_GLINK_RX_DONE) c->remote[i].valid = 0;
                    break;
                }
        break;
    case QCOM_GLINK_RX_INTENT_REQ: {
        UINT8 granted = 0;
        c = by_rcid(g, param1);
        if (c && c->up && param2 <= c->intent_size)
            for (i = 0; i < c->intent_count; ++i)
                if (!c->local[i].advertised && !c->local[i].busy) {
                    if (advertise(g, c, i) != QcomGlinkOk) return 0;
                    granted = 1;
                    break;
                }
        /* A refusal is not free: the remote asked for room because it has a message for us,
         * and "no" means that message stays on its side. Count it (and remember the size it
         * wanted) so the owner's report can point at the intent pool instead of at silence. */
        if (!granted) {
            g->intent_req_refused++;
            g->last_intent_req_size = param2;
        }
        if (command(g, (UINT16)QCOM_GLINK_RX_INTENT_REQ_ACK, c ? c->lcid : param1,
                    granted ? 1u : 0u) != QcomGlinkOk)
            return 0;
        break;
    }
    case QCOM_GLINK_RX_INTENT_REQ_ACK:
        c = by_rcid(g, param1);
        if (c && param2 == 0u) c->intent_asked = 0;
        break;
    case QCOM_GLINK_TX_DATA:
    case QCOM_GLINK_TX_DATA_CONT: {
        const INT32 rc = handle_data(g, cmd, param1, param2, avail);
        if (rc == 1) g->rx_messages++;
        return rc;
    }
    case QCOM_GLINK_READ_NOTIF:
        g->kick_pending = 1;
        break;
    case QCOM_GLINK_SIGNALS:
        break;
    default:
        return QcomGlinkCorrupt;
    }
    rx_advance(&g->rx, 8u);
    g->rx_messages++;
    return 1;
}

static VOID ring(QcomGlink *g)
{
    if (g->kick_pending && g->kick) {
        g->kick_pending = 0;
        g->kick(g->kick_context);
    }
}

INT32 qcom_glink_poll(QcomGlink *g)
{
    INT32 handled = 0;
    UINT32 budget;
    if (!g) return QcomGlinkArgument;
    if (g->broken) return QcomGlinkCorrupt;
    g->notify_sent = 0;
    progress(g);
    /* Bounded: at most one FIFO's worth of minimal messages per call. */
    for (budget = g->rx.length / 8u + 1u; g->rx.data && budget != 0u; --budget) {
        const INT32 rc = receive_one(g);
        if (rc < 0) {
            g->broken = 1;
            handled = rc;
            break;
        }
        if (rc == 0) break;
        ++handled;
    }
    if (!g->broken) progress(g);
    ring(g);
    return handled;
}

INT32 qcom_glink_send(QcomGlink *g, QcomGlinkChannel *c, const VOID *data, UINT32 length)
{
    const UINT8 *payload = (const UINT8 *)data;
    UINT8 h[16];
    UINT32 best = QCOM_GLINK_MAX_REMOTE_INTENTS;
    UINT32 k;
    if (!g || !c || (!data && length != 0u)) return QcomGlinkArgument;
    if (g->broken || !c->up) return QcomGlinkNotOpen;
    if (g->tx.length == 0u || length > g->tx.length ||
        align8(16u + length) > g->tx.length / 2u)
        return QcomGlinkTooBig;
    for (k = 0; k < QCOM_GLINK_MAX_REMOTE_INTENTS; ++k)
        if (c->remote[k].valid && !c->remote[k].busy && c->remote[k].size >= length &&
            (best == QCOM_GLINK_MAX_REMOTE_INTENTS || c->remote[k].size < c->remote[best].size))
            best = k;
    if (best == QCOM_GLINK_MAX_REMOTE_INTENTS) {
        if (!c->intent_asked &&
            command(g, (UINT16)QCOM_GLINK_RX_INTENT_REQ, c->lcid, length) == QcomGlinkOk)
            c->intent_asked = 1;
        ring(g);
        return QcomGlinkAgain;
    }
    put16(h + 0, (UINT16)QCOM_GLINK_TX_DATA);
    put16(h + 2, c->lcid);
    put32(h + 4, c->remote[best].id);
    put32(h + 8, length);
    put32(h + 12, 0u);
    if (tx(g, h, 16, payload, length) != QcomGlinkOk) {
        /* Ask the remote to ring us once it has read, so the owner retries then. */
        const UINT32 head = *g->tx.head;
        const UINT32 tail = *g->tx.tail;
        if (!g->notify_sent && head < g->tx.length && tail < g->tx.length) {
            UINT32 raw;
            UINT8 m[8];
            put16(m + 0, (UINT16)QCOM_GLINK_READ_NOTIF);
            put16(m + 2, 0u);
            put32(m + 4, 0u);
            raw = tail <= head ? g->tx.length - head + tail : tail - head;
            if (raw >= GLINK_FULL_RESERVE + 8u) {
                tx_write(g, m, 8, 0, 0);
                g->notify_sent = 1;
            }
        }
        ring(g);
        return QcomGlinkAgain;
    }
    c->remote[best].busy = 1;
    c->tx_packets++;
    c->tx_bytes += length;
    ring(g);
    return QcomGlinkOk;
}

VOID qcom_glink_stats(const QcomGlink *g, const QcomGlinkChannel *c, QcomGlinkStats *out)
{
    UINT32 i;
    if (!g || !out) return;
    zero_bytes(out, sizeof *out);
    out->version_sent = g->version_sent ? 1u : 0u;
    out->version_acked = g->version_acked ? 1u : 0u;
    out->link_rx_messages = g->rx_messages;
    out->link_tx_messages = g->tx_messages;
    out->dropped = g->dropped;
    out->intent_req_refused = g->intent_req_refused;
    out->last_intent_req_size = g->last_intent_req_size;
    if (!c) return;
    out->local_open = (c->open_sent == 1u) ? 1u : 0u;
    out->open_acked = c->open_acked ? 1u : 0u;
    out->remote_open = c->remote_open ? 1u : 0u;
    out->up = c->up ? 1u : 0u;
    out->tx_packets = c->tx_packets;
    out->tx_bytes = c->tx_bytes;
    out->rx_packets = c->rx_packets;
    out->rx_bytes = c->rx_bytes;
    out->local_intent_bytes = c->intent_size;
    for (i = 0; i < c->intent_count; ++i)
        if (c->local[i].advertised) out->local_intents++;
    for (i = 0; i < QCOM_GLINK_MAX_REMOTE_INTENTS; ++i)
        if (c->remote[i].valid) out->remote_intents++;
}

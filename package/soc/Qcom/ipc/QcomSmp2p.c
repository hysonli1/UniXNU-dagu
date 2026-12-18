/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomSmp2p.h"

#include <string.h>

/* Word offsets: 0 magic, 1 version (bits 7:0) and features (31:8), 2 local pid (15:0) and
 * remote pid (31:16), 3 total entries (15:0) and valid entries (31:16), 4 flags, then five
 * words per entry: a 16-byte name and the value. */
#define QCOM_SMP2P_W_VERSION 1u
#define QCOM_SMP2P_W_PIDS    2u
#define QCOM_SMP2P_W_COUNTS  3u
#define QCOM_SMP2P_W_FLAGS   4u
#define QCOM_SMP2P_W_ENTRY(i) (5u + 5u * (UINT32)(i))

static VOID smp2p_barrier(VOID)
{
#if defined(__aarch64__) && defined(KERNEL)
    __asm__ volatile("dmb oshst" ::: "memory");
#endif
}

static INT32 smp2p_same_name(const volatile UINT32 *entry, const CHAR8 *name)
{
    UINT32 i;

    for (i = 0; i < QCOM_SMP2P_NAME_BYTES; ++i) {
        const CHAR8 c = (CHAR8)(entry[i / 4u] >> (8u * (i % 4u)));
        if (c != name[i]) {
            return 0;
        }
        if (!c) {
            return 1;
        }
    }
    /* A name that fills all 16 bytes is rejected by the writer, so a full match here
     * means both sides stored the same 15-character name. */
    return 1;
}

VOID qcom_smp2p_init_out(QcomSmp2p *smp2p, volatile UINT32 *out, UINT16 local_pid,
                         UINT16 remote_pid)
{
    UINT32 i;

    if (!smp2p || !out) {
        return;
    }
    memset(smp2p, 0, sizeof(*smp2p));
    smp2p->out = out;
    smp2p->local_pid = local_pid;
    smp2p->remote_pid = remote_pid;
    for (i = 0; i < QCOM_SMP2P_ITEM_BYTES / 4u; ++i) {
        out[i] = 0u;
    }
    smp2p_barrier();
    out[0] = QCOM_SMP2P_MAGIC;
    out[QCOM_SMP2P_W_PIDS] = (UINT32)local_pid | (UINT32)remote_pid << 16;
    out[QCOM_SMP2P_W_COUNTS] = QCOM_SMP2P_MAX_ENTRIES;
    smp2p_barrier();
    out[QCOM_SMP2P_W_VERSION] = QCOM_SMP2P_VERSION |
                                (QCOM_SMP2P_FEATURE_SSR_ACK << 8);
    smp2p_barrier();
}

INT32 qcom_smp2p_add_entry(QcomSmp2p *smp2p, const CHAR8 *name)
{
    UINT32 words[4] = {0u, 0u, 0u, 0u};
    UINT32 i, base, valid;

    if (!smp2p || !smp2p->out || !name) {
        return QcomSmp2pBadArg;
    }
    for (i = 0; i < QCOM_SMP2P_NAME_BYTES && name[i]; ++i) {
    }
    if (i >= QCOM_SMP2P_NAME_BYTES) {
        return QcomSmp2pBadArg; /* no room for the terminating zero */
    }
    valid = smp2p->out[QCOM_SMP2P_W_COUNTS] >> 16;
    if (valid >= QCOM_SMP2P_MAX_ENTRIES) {
        return QcomSmp2pNoSpace;
    }
    for (i = 0; i < QCOM_SMP2P_NAME_BYTES && name[i]; ++i) {
        words[i / 4u] |= (UINT32)(UINT8)name[i] << (8u * (i % 4u));
    }
    base = QCOM_SMP2P_W_ENTRY(valid);
    for (i = 0; i < 4u; ++i) {
        smp2p->out[base + i] = words[i];
    }
    smp2p->out[base + 4u] = 0u;
    smp2p_barrier();
    smp2p->out[QCOM_SMP2P_W_COUNTS] = QCOM_SMP2P_MAX_ENTRIES | (valid + 1u) << 16;
    smp2p_barrier();
    return (INT32)valid;
}

INT32 qcom_smp2p_update(QcomSmp2p *smp2p, INT32 index, UINT32 mask, UINT32 value)
{
    volatile UINT32 *slot;
    UINT32 old, next;

    if (!smp2p || !smp2p->out || index < 0 || (UINT32)index >= QCOM_SMP2P_MAX_ENTRIES) {
        return 0;
    }
    slot = &smp2p->out[QCOM_SMP2P_W_ENTRY(index) + 4u];
    old = *slot;
    next = (old & ~mask) | (value & mask);
    if (next == old) {
        return 0;
    }
    *slot = next;
    smp2p_barrier();
    return 1;
}

UINT32 qcom_smp2p_out_value(const QcomSmp2p *smp2p, INT32 index)
{
    if (!smp2p || !smp2p->out || index < 0 || (UINT32)index >= QCOM_SMP2P_MAX_ENTRIES) {
        return 0u;
    }
    return smp2p->out[QCOM_SMP2P_W_ENTRY(index) + 4u];
}

INT32 qcom_smp2p_check_in(const volatile UINT32 *in, UINT16 local_pid, UINT16 remote_pid)
{
    UINT32 counts;

    if (!in) {
        return QcomSmp2pBadArg;
    }
    if (in[0] != QCOM_SMP2P_MAGIC) {
        return QcomSmp2pBadMagic;
    }
    if ((in[QCOM_SMP2P_W_VERSION] & 0xffu) != QCOM_SMP2P_VERSION) {
        return QcomSmp2pBadVersion;
    }
    /* The remote writes its own pid as the local one. */
    if (in[QCOM_SMP2P_W_PIDS] != ((UINT32)remote_pid | (UINT32)local_pid << 16)) {
        return QcomSmp2pBadPid;
    }
    counts = in[QCOM_SMP2P_W_COUNTS];
    if ((counts & 0xffffu) > QCOM_SMP2P_MAX_ENTRIES ||
        (counts >> 16) > (counts & 0xffffu)) {
        return QcomSmp2pBadCounts;
    }
    return QcomSmp2pOk;
}

INT32 qcom_smp2p_find_in(const QcomSmp2p *smp2p, const CHAR8 *name)
{
    UINT32 valid, i;

    if (!smp2p || !smp2p->in || !name) {
        return QcomSmp2pMissing;
    }
    valid = smp2p->in[QCOM_SMP2P_W_COUNTS] >> 16;
    for (i = 0; i < valid && i < QCOM_SMP2P_MAX_ENTRIES; ++i) {
        if (smp2p_same_name(&smp2p->in[QCOM_SMP2P_W_ENTRY(i)], name)) {
            return (INT32)i;
        }
    }
    return QcomSmp2pMissing;
}

UINT32 qcom_smp2p_in_value(const QcomSmp2p *smp2p, INT32 index)
{
    if (!smp2p || !smp2p->in || index < 0 || (UINT32)index >= QCOM_SMP2P_MAX_ENTRIES) {
        return 0u;
    }
    return smp2p->in[QCOM_SMP2P_W_ENTRY(index) + 4u];
}

INT32 qcom_smp2p_in_bits(const QcomSmp2p *smp2p, const CHAR8 *name, UINT32 mask,
                         UINT32 *bits)
{
    const INT32 index = qcom_smp2p_find_in(smp2p, name);

    if (!bits) {
        return QcomSmp2pBadArg;
    }
    if (index < 0) {
        return QcomSmp2pMissing;
    }
    *bits = qcom_smp2p_in_value(smp2p, index) & mask;
    return QcomSmp2pOk;
}

INT32 qcom_smp2p_service(QcomSmp2p *smp2p, const CHAR8 *entry, UINT32 *value,
                         UINT32 *changed)
{
    INT32 ring = 0;
    INT32 index;

    if (!smp2p || !smp2p->out || !value || !changed) {
        return 0;
    }
    *value = 0u;
    *changed = 0u;
    if (qcom_smp2p_check_in(smp2p->in, smp2p->local_pid, smp2p->remote_pid) != QcomSmp2pOk) {
        return 0;
    }
    if (!smp2p->negotiated) {
        const UINT32 ours = smp2p->out[QCOM_SMP2P_W_VERSION];
        const UINT32 theirs = smp2p->in[QCOM_SMP2P_W_VERSION];

        if ((ours & 0xffu) == (theirs & 0xffu)) {
            const UINT32 features = (ours >> 8) & (theirs >> 8);
            if (features != (ours >> 8)) {
                smp2p->out[QCOM_SMP2P_W_VERSION] = (ours & 0xffu) | features << 8;
                smp2p_barrier();
                ring = 1;
            }
            smp2p->ssr_ack_enabled = (features & QCOM_SMP2P_FEATURE_SSR_ACK) != 0u;
            smp2p->negotiated = 1;
        }
    }
    if (smp2p->ssr_ack_enabled) {
        const UINT8 done = (smp2p->in[QCOM_SMP2P_W_FLAGS] &
                            QCOM_SMP2P_FLAG_RESTART_DONE) != 0u;
        if (done != smp2p->ssr_acked) {
            UINT32 flags = smp2p->out[QCOM_SMP2P_W_FLAGS];
            smp2p->ssr_acked = done;
            flags = done ? flags | QCOM_SMP2P_FLAG_RESTART_ACK
                         : flags & ~QCOM_SMP2P_FLAG_RESTART_ACK;
            smp2p->out[QCOM_SMP2P_W_FLAGS] = flags;
            smp2p_barrier();
            ring = 1;
        }
    }
    if (entry) {
        index = qcom_smp2p_find_in(smp2p, entry);
        if (index >= 0) {
            const UINT32 now = qcom_smp2p_in_value(smp2p, index);
            *value = now;
            *changed = now ^ smp2p->last[index];
            smp2p->last[index] = now;
            smp2p->seen_entries = (UINT32)index + 1u;
        }
    }
    return ring;
}

INT32 qcom_smp2p_raise(QcomSmp2p *smp2p, INT32 index, UINT32 bits, QcomSmp2pKick kick,
                       void *context)
{
    if (!qcom_smp2p_update(smp2p, index, bits, bits)) {
        return 0;
    }
    if (kick) {
        kick(context);
    }
    return 1;
}

INT32 qcom_smp2p_clear(QcomSmp2p *smp2p, INT32 index, UINT32 bits, QcomSmp2pKick kick,
                       void *context)
{
    if (!qcom_smp2p_update(smp2p, index, bits, 0u)) {
        return 0;
    }
    if (kick) {
        kick(context);
    }
    return 1;
}

INT32 qcom_smp2p_read_smem_entry(const QcomSmem *smem, const QcomSmemPartition *partition,
                                 UINT16 item, UINT16 local_pid, UINT16 remote_pid,
                                 const CHAR8 *entry_name, UINT32 *bits_out,
                                 UINT32 *offset_out, UINT32 *size_out)
{
    UINT32 offset = 0u;
    UINT32 size = 0u;
    volatile UINT32 *in;
    QcomSmp2p view;
    INT32 entry;

    if (!smem || !smem->base || !partition || !entry_name || !bits_out) {
        return 0;
    }
    if (qcom_smem_find(smem, partition, item, &offset, &size) != QcomSmemOk) {
        return 0;
    }
    if (size < QCOM_SMP2P_ITEM_BYTES) {
        return 0;
    }
    if (offset_out) *offset_out = offset;
    if (size_out) *size_out = size;
    in = (volatile UINT32 *)(smem->base + offset);
    if (qcom_smp2p_check_in(in, local_pid, remote_pid) != QcomSmp2pOk) {
        return 0;
    }
    memset(&view, 0, sizeof(view));
    view.in = in;
    view.local_pid = local_pid;
    view.remote_pid = remote_pid;
    entry = qcom_smp2p_find_in(&view, entry_name);
    if (entry < 0) {
        return 0;
    }
    *bits_out = qcom_smp2p_in_value(&view, entry);
    return 1;
}

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared memory point-to-point state (SMP2P).
 *
 * Each side owns one SMEM item holding named 32-bit entries that the other side watches;
 * a change is signalled with an IPCC doorbell. This is the item layout plus the
 * bookkeeping for both directions: our outbound item (entries whose bits we set) and the
 * remote's inbound item (entries whose bit changes become events). Doorbells and SMEM
 * placement belong to the caller.
 *
 * By convention our outbound entry is "master-kernel" and the remote's inbound entry is
 * "slave-kernel"; the latter carries that side's FATAL/READY/HANDOVER/STOP_ACK bits.
 * Outbound bits are written through qcom_smp2p_raise()/qcom_smp2p_clear(), which ring the
 * doorbell only when the value actually changed. */
#ifndef QCOM_SMP2P_H
#define QCOM_SMP2P_H

#include "types.h"
#include "QcomSmem.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_SMP2P_MAGIC             0x504d5324u /* "$SMP" */
#define QCOM_SMP2P_VERSION           1u
#define QCOM_SMP2P_FEATURE_SSR_ACK   1u
#define QCOM_SMP2P_FLAG_RESTART_DONE 1u
#define QCOM_SMP2P_FLAG_RESTART_ACK  2u
#define QCOM_SMP2P_MAX_ENTRIES       16u
#define QCOM_SMP2P_ITEM_BYTES        (20u + 20u * QCOM_SMP2P_MAX_ENTRIES)
#define QCOM_SMP2P_NAME_BYTES        16u

enum {
    QcomSmp2pOk = 0,
    QcomSmp2pBadMagic = -1,
    QcomSmp2pBadVersion = -2,
    QcomSmp2pBadPid = -3,
    QcomSmp2pBadCounts = -4,
    QcomSmp2pMissing = -5,
    QcomSmp2pNoSpace = -6,
    QcomSmp2pBadArg = -7,
};

/* The two items' storage: 32-bit aligned, possibly device memory. `in` may stay null
 * until the remote has published its item. */
typedef struct {
    volatile UINT32 *out;
    volatile UINT32 *in;
    UINT16 local_pid, remote_pid;
    UINT8 negotiated, ssr_ack_enabled, ssr_acked;
    UINT32 last[QCOM_SMP2P_MAX_ENTRIES]; /* inbound values last seen, by entry index */
    UINT32 seen_entries;
} QcomSmp2p;

/* Rings the remote after our outbound item changed; returns 0 on success. */
typedef INT32 (*QcomSmp2pKick)(void *context);

/* Writes a fresh outbound item (zeroes, header, then the version word last so the remote
 * never sees a half-made item). */
VOID qcom_smp2p_init_out(QcomSmp2p *smp2p, volatile UINT32 *out, UINT16 local_pid,
                         UINT16 remote_pid);

/* Adds a named outbound entry and returns its index, or QcomSmp2pNoSpace when full. */
INT32 qcom_smp2p_add_entry(QcomSmp2p *smp2p, const CHAR8 *name);

/* Replaces the bits in mask of outbound entry index; returns 1 when the value changed
 * (the caller rings the doorbell), 0 when it did not. */
INT32 qcom_smp2p_update(QcomSmp2p *smp2p, INT32 index, UINT32 mask, UINT32 value);
UINT32 qcom_smp2p_out_value(const QcomSmp2p *smp2p, INT32 index);

/* Validates an inbound item (magic, version, the pids as seen from the other side);
 * QcomSmp2pOk when usable. */
INT32 qcom_smp2p_check_in(const volatile UINT32 *in, UINT16 local_pid, UINT16 remote_pid);
/* Index of the named inbound entry, or QcomSmp2pMissing. */
INT32 qcom_smp2p_find_in(const QcomSmp2p *smp2p, const CHAR8 *name);
UINT32 qcom_smp2p_in_value(const QcomSmp2p *smp2p, INT32 index);

/* Reads the bits in mask of the named inbound entry; QcomSmp2pMissing when the remote has
 * not published that entry. */
INT32 qcom_smp2p_in_bits(const QcomSmp2p *smp2p, const CHAR8 *name, UINT32 mask,
                         UINT32 *bits);

/* Called on every doorbell from the remote: agrees the features once, answers a restart
 * with the restart ack flag, and reports the bits of the named inbound entry that changed
 * since the last call and its current value. Returns 1 when our item changed and the
 * remote has to be rung. */
INT32 qcom_smp2p_service(QcomSmp2p *smp2p, const CHAR8 *entry, UINT32 *value,
                         UINT32 *changed);

/* Sets (or clears) the bits of outbound entry index and rings the remote through kick when
 * the value changed. Returns 1 when the remote was rung. */
INT32 qcom_smp2p_raise(QcomSmp2p *smp2p, INT32 index, UINT32 bits, QcomSmp2pKick kick,
                       void *context);
INT32 qcom_smp2p_clear(QcomSmp2p *smp2p, INT32 index, UINT32 bits, QcomSmp2pKick kick,
                       void *context);

/* Locates inbound SMP2P `item` in `partition`, validates it against (local_pid, remote_pid),
 * and reads the value of `entry_name` (e.g. "slave-kernel"). Returns 1 on hit (filling
 * `*bits_out` and optional `*offset_out` / `*size_out`), 0 otherwise. */
INT32 qcom_smp2p_read_smem_entry(const QcomSmem *smem, const QcomSmemPartition *partition,
                                 UINT16 item, UINT16 local_pid, UINT16 remote_pid,
                                 const CHAR8 *entry_name, UINT32 *bits_out,
                                 UINT32 *offset_out, UINT32 *size_out);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_SMP2P_H */

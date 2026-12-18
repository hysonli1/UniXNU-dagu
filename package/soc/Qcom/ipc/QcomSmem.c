/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "QcomSmem.h"

#include <string.h>

#define QCOM_SMEM_TOC_MAGIC   0x434f5424u /* "$TOC" */
#define QCOM_SMEM_PART_MAGIC  0x54525024u /* "$PRT" */
#define QCOM_SMEM_CANARY      0xa5a5u
#define QCOM_SMEM_TOC_HEADER  32u
#define QCOM_SMEM_TOC_ENTRY   48u
#define QCOM_SMEM_PART_HEADER 32u
#define QCOM_SMEM_ITEM_ENTRY  16u

UINT32 qcom_smem_read32(const QcomSmem *smem, UINT32 offset)
{
    return *(volatile UINT32 *)(smem->base + offset);
}

VOID qcom_smem_write32(const QcomSmem *smem, UINT32 offset, UINT32 value)
{
    *(volatile UINT32 *)(smem->base + offset) = value;
#if defined(__aarch64__) && defined(KERNEL)
    __asm__ volatile("dmb oshst" ::: "memory");
#endif
}

static UINT32 smem_rd(const QcomSmem *smem, UINT32 at)
{
    return qcom_smem_read32(smem, at);
}

static INT32 smem_fits(UINT64 at, UINT64 length, UINT64 size)
{
    return at <= size && length <= size - at;
}

static UINT32 smem_align_up(UINT32 value, UINT32 to)
{
    return (value + to - 1u) & ~(to - 1u);
}

/* Walks the uncached list up to its end mark. Returns the entry offset when the item is
 * found, or the end offset when it is not. */
static INT32 smem_walk_uncached(const QcomSmem *smem, const QcomSmemPartition *partition,
                                UINT16 item, UINT32 *at_out, BOOL *found)
{
    const UINT32 end = smem_rd(smem, partition->offset + 12u);
    UINT32 at = QCOM_SMEM_PART_HEADER;

    *found = 0;
    while (at < end) {
        UINT32 word0, bytes, pads, padding_header;

        if (!smem_fits(at, QCOM_SMEM_ITEM_ENTRY, end)) {
            return QcomSmemCorrupt;
        }
        word0 = smem_rd(smem, partition->offset + at);
        bytes = smem_rd(smem, partition->offset + at + 4u);
        pads = smem_rd(smem, partition->offset + at + 8u);
        if ((word0 & 0xffffu) != QCOM_SMEM_CANARY) {
            return QcomSmemCorrupt;
        }
        padding_header = pads >> 16;
        if ((UINT64)at + QCOM_SMEM_ITEM_ENTRY + padding_header + bytes > end) {
            return QcomSmemCorrupt;
        }
        if ((word0 >> 16) == item) {
            *found = 1;
            *at_out = at;
            return QcomSmemOk;
        }
        at += QCOM_SMEM_ITEM_ENTRY + padding_header + bytes;
    }
    if (at != end) {
        return QcomSmemCorrupt;
    }
    *at_out = at;
    return QcomSmemOk;
}

INT32 qcom_smem_partition(const QcomSmem *smem, UINT16 host, UINT16 remote,
                          QcomSmemPartition *out)
{
    UINT32 toc, count, i;

    if (!smem || !smem->base || !out || smem->size < 0x2000u || (smem->size & 0xfffu) != 0u) {
        return QcomSmemNoTable;
    }
    toc = smem->size - 0x1000u;
    if (smem_rd(smem, toc) != QCOM_SMEM_TOC_MAGIC || smem_rd(smem, toc + 4u) != 1u) {
        return QcomSmemNoTable;
    }
    count = smem_rd(smem, toc + 8u);
    if (count > (0x1000u - QCOM_SMEM_TOC_HEADER) / QCOM_SMEM_TOC_ENTRY) {
        return QcomSmemNoTable;
    }
    for (i = 0; i < count; ++i) {
        const UINT32 entry = toc + QCOM_SMEM_TOC_HEADER + i * QCOM_SMEM_TOC_ENTRY;
        const UINT32 offset = smem_rd(smem, entry);
        const UINT32 size = smem_rd(smem, entry + 4u);
        const UINT32 hosts = smem_rd(smem, entry + 12u);
        const UINT32 cacheline = smem_rd(smem, entry + 16u);
        const UINT16 host0 = (UINT16)hosts;
        const UINT16 host1 = (UINT16)(hosts >> 16);
        UINT32 free_uncached, free_cached;

        if (!offset || !size) {
            continue;
        }
        if (!((host0 == host && host1 == remote) || (host0 == remote && host1 == host))) {
            continue;
        }
        if (!smem_fits(offset, size, toc) || size < QCOM_SMEM_PART_HEADER + 2u * QCOM_SMEM_ITEM_ENTRY ||
            (offset & 7u) != 0u) {
            return QcomSmemBadPartition;
        }
        if (cacheline & (cacheline - 1u)) {
            return QcomSmemBadPartition;
        }
        if (smem_rd(smem, offset) != QCOM_SMEM_PART_MAGIC ||
            smem_rd(smem, offset + 4u) != hosts ||
            smem_rd(smem, offset + 8u) != size) {
            return QcomSmemBadPartition;
        }
        free_uncached = smem_rd(smem, offset + 12u);
        free_cached = smem_rd(smem, offset + 16u);
        if (free_uncached < QCOM_SMEM_PART_HEADER || free_uncached > free_cached ||
            free_cached > size) {
            return QcomSmemBadPartition;
        }
        memset(out, 0, sizeof(*out));
        out->offset = offset;
        out->size = size;
        out->cacheline = cacheline ? cacheline : 8u;
        out->host0 = host0;
        out->host1 = host1;
        return QcomSmemOk;
    }
    return QcomSmemNoPartition;
}

INT32 qcom_smem_find(const QcomSmem *smem, const QcomSmemPartition *partition,
                     UINT16 item, UINT32 *offset, UINT32 *size)
{
    UINT32 at;
    BOOL found;
    INT32 rc;

    if (!smem || !partition || !offset || !size) {
        return QcomSmemNoTable;
    }
    rc = smem_walk_uncached(smem, partition, item, &at, &found);
    if (rc != QcomSmemOk) {
        return rc;
    }
    if (found) {
        const UINT32 bytes = smem_rd(smem, partition->offset + at + 4u);
        const UINT32 pads = smem_rd(smem, partition->offset + at + 8u);

        if ((pads & 0xffffu) > bytes) {
            return QcomSmemCorrupt;
        }
        *offset = partition->offset + at + QCOM_SMEM_ITEM_ENTRY + (pads >> 16);
        *size = bytes - (pads & 0xffffu);
        return QcomSmemOk;
    }
    /* Cached items: each entry sits at the end of its cache-line slot, data right below. */
    {
        const UINT32 header = smem_align_up(QCOM_SMEM_ITEM_ENTRY, partition->cacheline);
        const UINT32 last = smem_rd(smem, partition->offset + 16u);
        UINT32 entry;

        if (partition->size < header) {
            return QcomSmemCorrupt;
        }
        entry = partition->size - header;
        while (entry > last) {
            const UINT32 word0 = smem_rd(smem, partition->offset + entry);
            const UINT32 bytes = smem_rd(smem, partition->offset + entry + 4u);
            const UINT32 pads = smem_rd(smem, partition->offset + entry + 8u);

            if ((word0 & 0xffffu) != QCOM_SMEM_CANARY || bytes > entry ||
                (pads & 0xffffu) > bytes) {
                return QcomSmemCorrupt;
            }
            if ((word0 >> 16) == item) {
                *offset = partition->offset + entry - bytes;
                *size = bytes - (pads & 0xffffu);
                return QcomSmemOk;
            }
            if (entry < bytes + header) {
                return QcomSmemCorrupt;
            }
            entry -= bytes + header;
        }
    }
    return QcomSmemMissing;
}

INT32 qcom_smem_alloc(const QcomSmem *smem, const QcomSmemPartition *partition,
                      UINT16 item, UINT32 size)
{
    UINT32 at, offset, bytes, aligned, need, i;
    BOOL found;
    INT32 rc;

    if (!smem || !partition) {
        return QcomSmemNoTable;
    }
    rc = smem_walk_uncached(smem, partition, item, &at, &found);
    if (rc != QcomSmemOk) {
        return rc;
    }
    if (found) {
        return QcomSmemExists;
    }
    if (qcom_smem_find(smem, partition, item, &offset, &bytes) == QcomSmemOk) {
        return QcomSmemExists;
    }
    aligned = smem_align_up(size, 8u);
    need = QCOM_SMEM_ITEM_ENTRY + aligned;
    if (!size || aligned < size ||
        (UINT64)at + need > smem_rd(smem, partition->offset + 16u)) {
        return QcomSmemNoSpace;
    }
    qcom_smem_write32(smem, partition->offset + at, QCOM_SMEM_CANARY | (UINT32)item << 16);
    qcom_smem_write32(smem, partition->offset + at + 4u, aligned);
    /* Padding data at the tail, no padding before the data. */
    qcom_smem_write32(smem, partition->offset + at + 8u, aligned - size);
    qcom_smem_write32(smem, partition->offset + at + 12u, 0u);
    for (i = 0; i < aligned; i += 4u) {
        qcom_smem_write32(smem, partition->offset + at + QCOM_SMEM_ITEM_ENTRY + i, 0u);
    }
    /* The entry is complete before the free mark moves over it. */
    qcom_smem_write32(smem, partition->offset + 12u, at + need);
    return QcomSmemOk;
}

BOOL qcom_smem_hw_lock(volatile UINT8 *tcsr_base, UINT32 stride, UINT32 index,
                       UINT32 tries, UINT32 delay_us, VOID (*delay_us_fn)(UINT32),
                       UINT32 *waits_out)
{
    volatile UINT32 *reg;
    UINT32 spin;

    if (!tcsr_base || tries == 0u) {
        return 0;
    }
    reg = (volatile UINT32 *)(tcsr_base + (UINTN)stride * (UINTN)index);
    for (spin = 0u; spin < tries; ++spin) {
        if ((*reg & QCOM_TCSR_MUTEX_BIT) == 0u) {
            *reg = *reg | QCOM_TCSR_MUTEX_BIT;
#if defined(__aarch64__) && defined(KERNEL)
            __asm__ volatile("dsb sy" ::: "memory");
#endif
            if ((*reg & QCOM_TCSR_MUTEX_BIT) != 0u) {
                if (waits_out) {
                    *waits_out = spin;
                }
                return 1;
            }
        }
        if (delay_us != 0u && delay_us_fn) {
            delay_us_fn(delay_us);
        }
    }
    return 0;
}

VOID qcom_smem_hw_unlock(volatile UINT8 *tcsr_base, UINT32 stride, UINT32 index)
{
    volatile UINT32 *reg;

    if (!tcsr_base) {
        return;
    }
    reg = (volatile UINT32 *)(tcsr_base + (UINTN)stride * (UINTN)index);
    *reg = *reg & ~QCOM_TCSR_MUTEX_BIT;
#if defined(__aarch64__) && defined(KERNEL)
    __asm__ volatile("dsb sy" ::: "memory");
#endif
}

BOOL qcom_smem_crash_reason(const QcomSmem *smem, UINT16 item, CHAR8 *out, UINT32 cap,
                            UINT32 *raw_size_out)
{
    QcomSmemPartition global;
    UINT32 offset = 0u;
    UINT32 size = 0u;
    UINT32 n = 0u;

    if (raw_size_out) {
        *raw_size_out = 0u;
    }
    if (out && cap > 0u) {
        out[0] = 0;
    }
    if (!smem || !smem->base || !out || cap == 0u) {
        return 0;
    }
    memset(&global, 0, sizeof(global));
    if (qcom_smem_partition(smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) !=
        QcomSmemOk) {
        return 0;
    }
    if (qcom_smem_find(smem, &global, item, &offset, &size) != QcomSmemOk || size == 0u) {
        return 0;
    }
    if (raw_size_out) {
        *raw_size_out = size;
    }
    while (n + 1u < cap && n < size) {
        const UINT8 value = smem->base[offset + n];
        if (value == 0u) {
            break;
        }
        out[n] = (value >= 0x20u && value <= 0x7eu) ? (CHAR8)value : '.';
        ++n;
    }
    out[n] = 0;
    return n != 0u;
}

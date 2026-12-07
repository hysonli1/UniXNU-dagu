/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Qualcomm shared memory (SMEM) reader/writer.
 *
 * The region ends with a table of contents ("$TOC") describing the private partitions
 * two processors share. A partition ("$PRT") holds 32-bit aligned items: uncached ones
 * grow up from the partition header and are listed in file order; cached ones grow down
 * from the partition end and each entry sits at the end of its cache-line slot.
 *
 * Only aligned 32-bit accesses are made, so the same code runs over a device mapping.
 * Allocation must run with the SMEM hardware mutex already held; nothing here waits. */
#ifndef QCOM_SMEM_H
#define QCOM_SMEM_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define QCOM_SMEM_HOST_APPS   0u
#define QCOM_SMEM_HOST_GLOBAL 0xfffeu

typedef struct {
    volatile UINT8 *base;
    UINT32 size;
} QcomSmem;

typedef struct {
    UINT32 offset;   /* partition header, relative to the SMEM base */
    UINT32 size;
    UINT32 cacheline;
    UINT16 host0, host1;
} QcomSmemPartition;

enum {
    QcomSmemOk = 0,
    QcomSmemNoTable = -1,
    QcomSmemNoPartition = -2,
    QcomSmemBadPartition = -3,
    QcomSmemCorrupt = -4,
    QcomSmemExists = -5,
    QcomSmemNoSpace = -6,
    QcomSmemMissing = -7,
};

/* The partition shared by two hosts (pass QCOM_SMEM_HOST_GLOBAL twice for the global
 * partition). The header is validated against the TOC before it is returned. */
INT32 qcom_smem_partition(const QcomSmem *smem, UINT16 host, UINT16 remote,
                          QcomSmemPartition *out);

/* Offset of the item's data from the SMEM base and its usable size (the padding tail of
 * the item is already subtracted). QcomSmemMissing when the item does not exist. */
INT32 qcom_smem_find(const QcomSmem *smem, const QcomSmemPartition *partition,
                     UINT16 item, UINT32 *offset, UINT32 *size);

/* Allocates an uncached item of size bytes (rounded up to 8). QcomSmemExists when it is
 * already there, which callers that only need existence treat as success. */
INT32 qcom_smem_alloc(const QcomSmem *smem, const QcomSmemPartition *partition,
                      UINT16 item, UINT32 size);

UINT32 qcom_smem_read32(const QcomSmem *smem, UINT32 offset);
VOID qcom_smem_write32(const QcomSmem *smem, UINT32 offset, UINT32 value);

#ifdef __cplusplus
}
#endif

#endif /* QCOM_SMEM_H */

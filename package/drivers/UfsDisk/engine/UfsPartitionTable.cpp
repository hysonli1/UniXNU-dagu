/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/engine/UfsPartitionTable.cpp */
#include "UfsPartitionTable.h"

#include <string.h>

namespace dagu_ufsdisk {

namespace {

/* 4 KiB outer-GPT sector, one full 32 KiB entry table (256 x 128 B) and the 20 KiB inner prelude.
 * File-scope, zero-initialised, page aligned: no constructor, no heap. */
alignas(UFSDISK_PHYS_BLOCK_BYTES) UINT8 gGptSector[UFSDISK_PHYS_BLOCK_BYTES];
alignas(UFSDISK_PHYS_BLOCK_BYTES) UINT8 gGptEntries[32U * 1024U];
alignas(UFSDISK_PHYS_BLOCK_BYTES) UINT8 gInnerPrelude[5U * UFSDISK_PHYS_BLOCK_BYTES];

#if !defined(UFSDISK_HOST_TEST)
INT32 halLunRead4k(VOID *ctx, UINT32 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dst)
{
    (VOID)ctx;
    if (lun > 0xFFU) {
        return kUfsStatusBadArgument;
    }
    return halRead4k(static_cast<UINT8>(lun), lba4k, blocks4k, dst);
}
#endif

const UfsPartitionIo *partitionDefaultIo()
{
#if defined(UFSDISK_HOST_TEST)
    /* The host suite never links the HAL; every scan injects a simulated reader instead. */
    return nullptr;
#else
    static const UfsPartitionIo io = {nullptr, &halLunRead4k};
    return &io;
#endif
}

/* GPT entry name field is UTF-16LE; keep the low byte of every BMP Latin-1 code unit. */
VOID copyEntryName(const UINT8 *entry128, CHAR8 *out, UINTN cap)
{
    UINTN i = 0;
    for (; i + 1U < cap; ++i) {
        const UINT16 ch = ufsLoadLe16(entry128 + 56U + 2U * i);
        if (ch == 0U) {
            break;
        }
        out[i] = (ch >= 0x20U && ch <= 0x7EU) ? static_cast<CHAR8>(ch) : static_cast<CHAR8>('?');
    }
    out[i] = '\0';
}

} /* namespace */

/* ------------------------------------------------------------------------------------------------
 * One LUN's outer 4 KiB GPT
 * ---------------------------------------------------------------------------------------------- */

BOOL UfsPartitionTable::parseLunGpt(UINT32 lun, const UfsPartitionIo &io, PartitionRecord *outRecords,
                                    UINT32 maxRecords, UINT32 *outCount, const CHAR8 **why)
{
    if (outCount == nullptr) {
        return FALSE;
    }
    *outCount = 0;
    if (io.read4kLun == nullptr) {
        if (why != nullptr) {
            *why = "no partition read backend";
        }
        return FALSE;
    }
    if (maxRecords == 0U) {
        return TRUE;
    }

    /* Primary GPT header lives in 4 KiB block 1 of every LUN. */
    if (io.read4kLun(io.ctx, lun, 1ULL, 1U, gGptSector) != kUfsStatusOk) {
        if (why != nullptr) {
            *why = "outer GPT header read failed";
        }
        return FALSE;
    }

    GptHeaderFields hdr{};
    if (!parseAndVerifyGptHeader(gGptSector, UFSDISK_PHYS_BLOCK_BYTES, 1ULL, &hdr, why)) {
        return FALSE;
    }

    const UINTN tableBytes = static_cast<UINTN>(hdr.entryCount) * hdr.entrySize;
    if (hdr.entriesLba < 2ULL || tableBytes == 0U || tableBytes > sizeof(gGptEntries)) {
        if (why != nullptr) {
            *why = "outer GPT entry table geometry unsupported";
        }
        return FALSE;
    }
    const UINT32 tableBlocks = static_cast<UINT32>((tableBytes + UFSDISK_PHYS_BLOCK_BYTES - 1U) /
                                                   UFSDISK_PHYS_BLOCK_BYTES);
    if (io.read4kLun(io.ctx, lun, hdr.entriesLba, tableBlocks, gGptEntries) != kUfsStatusOk) {
        if (why != nullptr) {
            *why = "outer GPT entries read failed";
        }
        return FALSE;
    }
    if (ufsCrc32(gGptEntries, tableBytes) != hdr.entriesCrc) {
        if (why != nullptr) {
            *why = "outer GPT entries CRC32 mismatch";
        }
        return FALSE;
    }

    UINT32 count = 0;
    for (UINT32 i = 0; i < hdr.entryCount && count < maxRecords; ++i) {
        const UINT8 *entry = gGptEntries + static_cast<UINTN>(i) * 128U;
        if (!ufsEntryTypeNonZero(entry)) {
            continue;
        }
        const UINT64 first = ufsLoadLe64(entry + 32U);
        const UINT64 last = ufsLoadLe64(entry + 40U);
        if (first < hdr.firstUsableLba || last < first || last > hdr.lastUsableLba) {
            if (why != nullptr) {
                *why = "outer GPT partition entry out of usable bounds";
            }
            return FALSE;
        }
        /* Reject overlapping partitions on the same LUN, exactly like the reference root scanner. */
        for (UINT32 prior = 0; prior < count; ++prior) {
            const PartitionRecord &o = outRecords[prior];
            if (o.lun == lun && first <= (o.first4k + o.blocks4k - 1ULL) && o.first4k <= last) {
                if (why != nullptr) {
                    *why = "outer GPT partition overlap";
                }
                return FALSE;
            }
        }
        PartitionRecord &rec = outRecords[count];
        copyEntryName(entry, rec.name, kPartitionNameChars);
        rec.lun = lun;
        rec.first4k = first;
        rec.blocks4k = last - first + 1ULL;
        count += 1U;
    }
    *outCount = count;
    return TRUE;
}

/* ------------------------------------------------------------------------------------------------
 * Whole-device scan: LUN 0..7 outer GPTs, `unixnu` geometry, inner disk0 512 B GPT
 * ---------------------------------------------------------------------------------------------- */

BOOL UfsPartitionTable::scan(const UfsPartitionIo *io, UnixnuDiskGeometry *outGeom, const CHAR8 **why)
{
    if (why != nullptr) {
        *why = nullptr;
    }
    __atomic_store_n(&valid_, FALSE, __ATOMIC_RELEASE);

    const UfsPartitionIo *rd = (io != nullptr) ? io : partitionDefaultIo();
    if (rd == nullptr || rd->read4kLun == nullptr) {
        if (why != nullptr) {
            *why = "no partition I/O backend available";
        }
        return FALSE;
    }

    recordCount_ = 0;
    UINT32 total = 0;
    for (UINT32 lun = 0; lun < kPartitionMaxLuns && total < kPartitionMaxRecords; ++lun) {
        UINT32 n = 0;
        const CHAR8 *lunWhy = nullptr;
        if (!parseLunGpt(lun, *rd, records_ + total, kPartitionMaxRecords - total, &n, &lunWhy)) {
            if (lun == 0U) {
                /* LUN 0 is the only boot disk: an unusable GPT there must fail closed. The other
                 * LUNs are firmware/modem payloads that may legitimately carry no GPT at all. */
                if (why != nullptr) {
                    *why = (lunWhy != nullptr) ? lunWhy : "LUN 0 outer GPT unusable";
                }
                return FALSE;
            }
            continue;
        }
        total += n;
    }
    recordCount_ = total;

    /* Locate the single `unixnu` partition on LUN 0. */
    BOOL found = FALSE;
    UINT64 unixnuFirst = 0;
    UINT64 unixnuBlocks = 0;
    for (UINT32 i = 0; i < total; ++i) {
        const PartitionRecord &rec = records_[i];
        if (rec.lun != 0U || strcmp(rec.name, "unixnu") != 0) {
            continue;
        }
        if (found) {
            if (why != nullptr) {
                *why = "duplicate unixnu partition on LUN 0";
            }
            return FALSE;
        }
        found = TRUE;
        unixnuFirst = rec.first4k;
        unixnuBlocks = rec.blocks4k;
    }
    if (!found) {
        if (why != nullptr) {
            *why = "no partition named unixnu on LUN 0";
        }
        return FALSE;
    }

    /* Split 48.00 GiB unixnu into 47.00 GiB disk0 + 1.00 GiB log/export reserve. */
    if (unixnuBlocks <= UFSDISK_LOGRESERVE_BLOCKS_4K + 5ULL) {
        if (why != nullptr) {
            *why = "unixnu partition smaller than 1 GiB reserve + inner GPT";
        }
        return FALSE;
    }
    UnixnuDiskGeometry geom{};
    geom.valid = TRUE;
    geom.unixnuFirst4k = unixnuFirst;
    geom.unixnuBlocks4k = unixnuBlocks;
    geom.disk0First4k = unixnuFirst;
    geom.disk0Blocks4k = unixnuBlocks - UFSDISK_LOGRESERVE_BLOCKS_4K;
    geom.logReserveFirst4k = geom.disk0First4k + geom.disk0Blocks4k;
    geom.logReserveBlocks4k = UFSDISK_LOGRESERVE_BLOCKS_4K;

    /* Inner 512 B GPT of disk0: 20 KiB = 40 sectors at disk0 LBA 0 (4 KiB block 0..4). */
    if (rd->read4kLun(rd->ctx, 0U, geom.disk0First4k, 5U, gInnerPrelude) != kUfsStatusOk) {
        if (why != nullptr) {
            *why = "inner GPT prelude read failed";
        }
        return FALSE;
    }
    InnerApfsGptInfo inner{};
    if (!validateInnerDisk0Gpt(gInnerPrelude, sizeof(gInnerPrelude),
                               geom.disk0Blocks4k * UFSDISK_SECTORS_PER_PHYS_BLOCK, &inner, why)) {
        return FALSE;
    }
    if (!inner.is4kAligned) {
        if (why != nullptr) {
            *why = "inner Apple_APFS partition is not 4 KiB aligned";
        }
        return FALSE;
    }
    if ((inner.apfsLastLba512 / UFSDISK_SECTORS_PER_PHYS_BLOCK) >= geom.disk0Blocks4k) {
        if (why != nullptr) {
            *why = "inner Apple_APFS partition crosses the 47 GiB disk0 boundary";
        }
        return FALSE;
    }
    geom.innerGptValid = TRUE;
    geom.apfsPartFirst512 = inner.apfsFirstLba512;
    geom.apfsPartSectors512 = inner.apfsSectors512;

    ioCache_ = *rd;
    ioCached_ = TRUE;
    geom_ = geom;
    /* Records and geometry are published before `valid_`; readers acquire-load it. */
    __atomic_store_n(&valid_, TRUE, __ATOMIC_RELEASE);
    if (outGeom != nullptr) {
        *outGeom = geom;
    }
    return TRUE;
}

BOOL UfsPartitionTable::geometry(UnixnuDiskGeometry *outGeom) const
{
    if (outGeom == nullptr || !__atomic_load_n(&valid_, __ATOMIC_ACQUIRE)) {
        return FALSE;
    }
    *outGeom = geom_;
    return TRUE;
}

BOOL UfsPartitionTable::find(const CHAR8 *name, UINT32 *lun, UINT64 *first4k, UINT64 *blocks4k) const
{
    if (name == nullptr || lun == nullptr || first4k == nullptr || blocks4k == nullptr) {
        return FALSE;
    }
    if (!__atomic_load_n(&valid_, __ATOMIC_ACQUIRE)) {
        return FALSE;
    }
    for (UINT32 i = 0; i < recordCount_; ++i) {
        const PartitionRecord &rec = records_[i];
        if (strcmp(rec.name, name) == 0) {
            *lun = rec.lun;
            *first4k = rec.first4k;
            *blocks4k = rec.blocks4k;
            return TRUE;
        }
    }
    return FALSE;
}

INT32 UfsPartitionTable::read(UINT32 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dst,
                              const UfsPartitionIo *io) const
{
    const UfsPartitionIo *rd = io;
    if (rd == nullptr) {
        rd = ioCached_ ? &ioCache_ : partitionDefaultIo();
    }
    if (rd == nullptr || rd->read4kLun == nullptr || dst == nullptr || blocks4k == 0U ||
        lun >= kPartitionMaxLuns) {
        return kUfsStatusBadArgument;
    }
    const UINT32 maxChunk = static_cast<UINT32>(UFSDISK_MAX_XFER_BYTES / UFSDISK_PHYS_BLOCK_BYTES);
    UINT8 *out = static_cast<UINT8 *>(dst);
    UINT64 lba = lba4k;
    UINT64 remaining = blocks4k;
    while (remaining > 0ULL) {
        const UINT32 chunk = remaining > maxChunk ? maxChunk : static_cast<UINT32>(remaining);
        if (rd->read4kLun(rd->ctx, lun, lba, chunk, out) != kUfsStatusOk) {
            return kUfsStatusIoError;
        }
        out += static_cast<UINT64>(chunk) * UFSDISK_PHYS_BLOCK_BYTES;
        lba += chunk;
        remaining -= chunk;
    }
    return kUfsStatusOk;
}

/* ------------------------------------------------------------------------------------------------
 * Contract entry points & read-only lookup helpers
 * ---------------------------------------------------------------------------------------------- */

UfsPartitionTable *partitionTableInstance()
{
    /* Trivial constexpr construction: zero __mod_init_func slots. */
    static UfsPartitionTable gTable;
    return &gTable;
}

BOOL partitionScanAndValidate(UnixnuDiskGeometry *outGeom, const CHAR8 **why)
{
    return partitionScanAndValidateWithBackend(nullptr, outGeom, why);
}

BOOL partitionScanAndValidateWithBackend(const UfsPartitionIo *io, UnixnuDiskGeometry *outGeom,
                                         const CHAR8 **why)
{
    return partitionTableInstance()->scan(io, outGeom, why);
}

BOOL partitionGetGeometry(UnixnuDiskGeometry *outGeom)
{
    return partitionTableInstance()->geometry(outGeom);
}

BOOL partitionFindNamed(const CHAR8 *name, UINT32 *lun, UINT64 *first4k, UINT64 *blocks4k)
{
    return partitionTableInstance()->find(name, lun, first4k, blocks4k);
}

INT32 partitionReadBlocks(UINT32 lun, UINT64 lba4k, UINT32 blocks4k, VOID *dst)
{
    return partitionTableInstance()->read(lun, lba4k, blocks4k, dst, nullptr);
}

} /* namespace dagu_ufsdisk */

/* ------------------------------------------------------------------------------------------------
 * External C ABI (include/UfsDiskAbi.h §2) -- read-only partition lookup for the Audio ADSP loader.
 * ---------------------------------------------------------------------------------------------- */

extern "C" INT32 native_ufs_part_find(const CHAR8 *name, UINT32 *lun, UINT64 *first, UINT64 *blocks)
{
    return dagu_ufsdisk::partitionFindNamed(name, lun, first, blocks) ? 1 : 0;
}

extern "C" INT32 native_ufs_part_read(UINT32 lun, UINT64 lba, UINT32 blocks, VOID *dst)
{
    return (dagu_ufsdisk::partitionReadBlocks(lun, lba, blocks, dst) == dagu_ufsdisk::kUfsStatusOk)
               ? 1
               : 0;
}

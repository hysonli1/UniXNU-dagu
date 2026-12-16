/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/include/UfsGptLayout.h
 *
 * Pure GPT parser & CRC32 validator for:
 *   1. Outer UFS LUN 0..7 GPT (4096 B physical LBA: header at block 1, 128 B entries);
 *   2. Inner `unixnu` whole-disk GPT (512 B logical LBA: PMBR at +0, "EFI PART" at +512,
 *      Apple_APFS partition expected at 4 KiB-aligned LBA 40).
 *
 * Explicitly rejects legacy `SHNGROOT` manifests with a diagnostic reason so an unreflashed
 * 3-disk `unixnu` partition fails closed cleanly rather than being misinterpreted.
 */
#ifndef DAGU_UFSDISK_GPT_LAYOUT_H
#define DAGU_UFSDISK_GPT_LAYOUT_H

#include "UfsDiskAbi.h"

namespace dagu_ufsdisk {

/* Apple_APFS Partition Type GUID: 7C3457EF-0000-11AA-AA11-00306543ECAC (mixed-endian on disk) */
inline constexpr UINT8 kAppleApfsTypeGuid[16] = {
    0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11,
    0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC
};

inline UINT16 ufsLoadLe16(const UINT8 *p) {
    return static_cast<UINT16>(UINT16(p[0]) | (UINT16(p[1]) << 8));
}

inline UINT32 ufsLoadLe32(const UINT8 *p) {
    return UINT32(p[0]) | (UINT32(p[1]) << 8) | (UINT32(p[2]) << 16) | (UINT32(p[3]) << 24);
}

inline UINT64 ufsLoadLe64(const UINT8 *p) {
    return UINT64(ufsLoadLe32(p)) | (UINT64(ufsLoadLe32(p + 4)) << 32);
}

inline VOID ufsStoreLe32(UINT8 *p, UINT32 v) {
    p[0] = UINT8(v);
    p[1] = UINT8(v >> 8);
    p[2] = UINT8(v >> 16);
    p[3] = UINT8(v >> 24);
}

/* Standard IEEE 802.3 CRC-32 (reflected polynomial 0xEDB88320), bitwise & table-free */
inline UINT32 ufsCrc32(const UINT8 *data, UINTN length) {
    UINT32 crc = 0xFFFFFFFFU;
    for (UINTN i = 0; i < length; ++i) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8U; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xEDB88320U : 0U);
        }
    }
    return ~crc;
}

inline BOOL ufsBytesEqual(const UINT8 *a, const UINT8 *b, UINTN n) {
    for (UINTN i = 0; i < n; ++i) {
        if (a[i] != b[i]) return FALSE;
    }
    return TRUE;
}

inline BOOL ufsEntryTypeNonZero(const UINT8 *entry128) {
    for (unsigned i = 0; i < 16U; ++i) {
        if (entry128[i] != 0U) return TRUE;
    }
    return FALSE;
}

/* Match ASCII name against GPT entry UTF-16LE name field at entry+56 (36 UTF-16 code units) */
inline BOOL ufsGptEntryNameEquals(const UINT8 *entry128, const CHAR8 *asciiName) {
    if (!entry128 || !asciiName) return FALSE;
    const UINT8 *utf16 = entry128 + 56;
    for (unsigned i = 0; i < 36U; ++i) {
        const UINT16 ch = ufsLoadLe16(utf16 + 2U * i);
        const UINT8 want = static_cast<UINT8>(asciiName[i]);
        if (want == 0U) return ch == 0U;
        if (ch != want) return FALSE;
    }
    return asciiName[36] == '\0';
}

struct GptHeaderFields {
    UINT32 headerBytes;
    UINT32 headerCrc;
    UINT64 currentLba;
    UINT64 backupLba;
    UINT64 firstUsableLba;
    UINT64 lastUsableLba;
    UINT64 entriesLba;
    UINT32 entryCount;
    UINT32 entrySize;
    UINT32 entriesCrc;
};

/* Parse and verify a GPT header (92..sectorBytes) in-place without mutating `hdrSector` */
inline BOOL parseAndVerifyGptHeader(const UINT8 *hdrSector, UINT32 sectorBytes,
                                    UINT64 expectedCurrentLba, GptHeaderFields *out,
                                    const CHAR8 **why) {
    if (!hdrSector || !out || sectorBytes < 512U) {
        if (why) *why = "null GPT header buffer";
        return FALSE;
    }
    if (ufsLoadLe32(hdrSector) != 0x20494645U || ufsLoadLe32(hdrSector + 4) != 0x54524150U) {
        if (why) *why = "missing EFI PART signature";
        return FALSE;
    }
    const UINT32 hdrBytes = ufsLoadLe32(hdrSector + 12);
    if (hdrBytes < 92U || hdrBytes > sectorBytes) {
        if (why) *why = "invalid GPT header size";
        return FALSE;
    }
    /* Compute CRC32 with bytes [16..19] zeroed */
    UINT8 scratch[512];
    const UINT32 copyLen = hdrBytes <= sizeof(scratch) ? hdrBytes : static_cast<UINT32>(sizeof(scratch));
    if (hdrBytes > sizeof(scratch)) {
        if (why) *why = "GPT header exceeds 512 B";
        return FALSE;
    }
    for (UINT32 i = 0; i < copyLen; ++i) scratch[i] = hdrSector[i];
    scratch[16] = scratch[17] = scratch[18] = scratch[19] = 0U;
    const UINT32 storedCrc = ufsLoadLe32(hdrSector + 16);
    if (ufsCrc32(scratch, hdrBytes) != storedCrc) {
        if (why) *why = "GPT header CRC32 mismatch";
        return FALSE;
    }
    out->headerBytes    = hdrBytes;
    out->headerCrc      = storedCrc;
    out->currentLba     = ufsLoadLe64(hdrSector + 24);
    out->backupLba      = ufsLoadLe64(hdrSector + 32);
    out->firstUsableLba = ufsLoadLe64(hdrSector + 40);
    out->lastUsableLba  = ufsLoadLe64(hdrSector + 48);
    out->entriesLba     = ufsLoadLe64(hdrSector + 72);
    out->entryCount     = ufsLoadLe32(hdrSector + 80);
    out->entrySize      = ufsLoadLe32(hdrSector + 84);
    out->entriesCrc     = ufsLoadLe32(hdrSector + 88);

    if (out->currentLba != expectedCurrentLba) {
        if (why) *why = "GPT current_lba mismatch";
        return FALSE;
    }
    if (out->entrySize != 128U || out->entryCount == 0U || out->entryCount > 256U) {
        if (why) *why = "unsupported GPT entry size/count";
        return FALSE;
    }
    if (out->firstUsableLba > out->lastUsableLba || out->lastUsableLba >= out->backupLba) {
        if (why) *why = "invalid GPT usable LBA bounds";
        return FALSE;
    }
    return TRUE;
}

struct InnerApfsGptInfo {
    GptHeaderFields header;
    UINT64          apfsFirstLba512;
    UINT64          apfsLastLba512;
    UINT64          apfsSectors512;
    BOOL            is4kAligned;
};

/* Validate the first 20 KiB (five 4 KiB blocks = forty 512 B sectors, LBA 0..39) of disk0:
 *   - Sector 0 (0..511): PMBR with 0x55AA at [510..511], NOT legacy "SHNGROOT"
 *   - Sector 1 (512..1023): Primary GPT Header ("EFI PART", valid CRC32, backupLba < disk0Sectors512)
 *   - Sectors 2..33 (1024..17407): up to 128 GPT entries (valid entries CRC32)
 *   - Locates the Apple_APFS partition and verifies its bounds inside disk0.
 */
inline BOOL validateInnerDisk0Gpt(const UINT8 *first20KiB, UINTN bufBytes,
                                  UINT64 disk0Sectors512, InnerApfsGptInfo *out,
                                  const CHAR8 **why) {
    if (!first20KiB || !out || bufBytes < 34U * 512U) {
        if (why) *why = "inner GPT buffer smaller than 34 sectors";
        return FALSE;
    }
    /* Detect legacy 3-disk SHNGROOT manifest explicitly for clear operator diagnostics */
    if (ufsLoadLe32(first20KiB) == 0x474E4853U && ufsLoadLe32(first20KiB + 4) == 0x544F4F52U) {
        if (why) *why = "legacy SHNGROOT manifest found on unixnu (flash single-APFS image)";
        return FALSE;
    }
    if (first20KiB[510] != 0x55U || first20KiB[511] != 0xAAU) {
        if (why) *why = "missing PMBR 0x55AA signature on unixnu block 0";
        return FALSE;
    }
    GptHeaderFields hdr{};
    if (!parseAndVerifyGptHeader(first20KiB + 512U, 512U, 1ULL, &hdr, why)) {
        return FALSE;
    }
    if (hdr.backupLba >= disk0Sectors512) {
        if (why) *why = "inner GPT backup_lba exceeds 47 GiB disk0 boundary";
        return FALSE;
    }
    if (hdr.entriesLba != 2ULL) {
        if (why) *why = "inner GPT entries_lba is not 2";
        return FALSE;
    }
    const UINTN tableBytes = static_cast<UINTN>(hdr.entryCount) * hdr.entrySize;
    if (1024U + tableBytes > bufBytes) {
        if (why) *why = "inner GPT entry table exceeds inspection buffer";
        return FALSE;
    }
    const UINT8 *entries = first20KiB + 1024U;
    if (ufsCrc32(entries, tableBytes) != hdr.entriesCrc) {
        if (why) *why = "inner GPT entries CRC32 mismatch";
        return FALSE;
    }
    for (UINT32 i = 0; i < hdr.entryCount; ++i) {
        const UINT8 *e = entries + i * 128U;
        if (!ufsEntryTypeNonZero(e)) continue;
        if (!ufsBytesEqual(e, kAppleApfsTypeGuid, 16U)) continue;
        const UINT64 first512 = ufsLoadLe64(e + 32U);
        const UINT64 last512  = ufsLoadLe64(e + 40U);
        if (first512 < hdr.firstUsableLba || last512 > hdr.lastUsableLba || first512 > last512) {
            if (why) *why = "Apple_APFS partition entry out of usable GPT bounds";
            return FALSE;
        }
        out->header          = hdr;
        out->apfsFirstLba512 = first512;
        out->apfsLastLba512  = last512;
        out->apfsSectors512  = last512 - first512 + 1ULL;
        out->is4kAligned     = ((first512 % 8ULL) == 0ULL) && ((out->apfsSectors512 % 8ULL) == 0ULL);
        return TRUE;
    }
    if (why) *why = "no Apple_APFS partition found in inner GPT";
    return FALSE;
}

} /* namespace dagu_ufsdisk */

#endif /* DAGU_UFSDISK_GPT_LAYOUT_H */

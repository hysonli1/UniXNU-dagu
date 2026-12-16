/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Single-authority SM8250 ("kona", dagu) Apps SMMU (apps_smmu@15000000) controller.
 *
 * Why this exists (Wave 3 W3-2):
 *   Previously six consumers (UsbDagu, Media/Audio, NativeUfs UFS + DPU, Wifi/PCIe0, and
 *   Media/Video IRIS2) each mapped 0x15000000 independently, guessed free SMR slots and
 *   context banks without a shared lock or shadow table, risked clobbering a translating
 *   bypass bank (D1-2), mapped 0x15000000 with default cacheable attributes in some paths
 *   (D1-5), or issued global GR0_TLBIALLNSNH invalidates that disturbed other masters (D1-3).
 *
 * This Layer-1 unit (linked once into libDaguQcom.a) is the sole owner of 0x15000000:
 *   - Maps 0x15000000 (0xD0000 bytes) once with DAGU_MMIO_CACHE_INHIBIT via DaguMmioWindow.
 *   - Serializes all hardware accesses and shadow state behind one zero-initialized .bss
 *     DaguMmioLock (one-byte TAS spinlock, usable before IOWorkLoop — R4).
 *   - Adopt() snapshots hardware geometry, freezes every bootloader SMR+CB whose CB has
 *     SCTLR.M == 1 as IMMUTABLE (R2: UEFI MDSS / active firmware translations are never
 *     touched), records busy/occupied banks (TTBR0 != 0, VMID != 0, S2 CBAR, orphan S2CR),
 *     and selects a safe shared bypass bank (default NUMCB-1, scanning downward if busy).
 *   - Enforces ARM SMMUv2 stream-match overlap checks against every valid SMR under lock
 *     before installing any bypass or translating route.
 *   - Supports multi-stream shared bypass (USB 0x0000, UFS 0x00E0 with quiesced exact-SMR
 *     release, ADSP 0x1801) with SCTLR.M guard, S2CR-before-SMR write order, readback checks,
 *     and reference-counted DetachBypass() for clean handover/teardown.
 *   - Supports Stage-1 translating domains (WiFi 0x1C01, Video 0x2100/0x0400, DPU
 *     0x0820/0x0402 fresh cold-boot and warm-boot adopt) with pre-enable & post-enable
 *     readback validation, optional CB_ACTLR (0x103) programming, post-enable ACTLR.CPRE
 *     clear (MMU-500 errata 841119/826419), full atomic rollback on any failure, and
 *     strictly per-bank localized TLBI (CB_S1_TLBIASID / TLBIALL / TLBIVA / TLBIVAL +
 *     CB_TLBSYNC; never global GR0_TLBIALLNSNH).
 *   - Pure injectable QcomAppsSmmuIo backend for deterministic host unit tests.
 *   - Zero static constructors (0 __mod_init_func slots, 0 __GLOBAL__sub_I_* symbols).
 */
#ifndef DAGU_QCOM_APPS_SMMU_H
#define DAGU_QCOM_APPS_SMMU_H

#include "types.h"
#include "mmio/DaguMmio.h"
#include "IoSmmuPgtable.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

namespace dagu_qcom {

/* ============================================================================================
 * 1. Hardware Constants & Canonical SM8250-AC Apps SMMU Register Map
 *
 * Live SM8250-AC (dagu) verified via usb.smmu:
 *   base = 0x15000000, size = 0x000D0000
 *   IDR0 = 0x4C017E57 (S1TS=1, NUMSMRG=87)
 *   IDR1 = 0x6000004A (PAGESIZE=4K, NUMPAGENDXB=6 -> 128 pages, NUMCB=74, bypassBank=73)
 *   total MMIO span = (128 + 74) * 4096 = 0xCA000 <= 0xD0000.
 * ============================================================================================ */

constexpr UINT64 kAppsSmmuBase = 0x15000000ULL;
constexpr UINT32 kAppsSmmuSize = 0x000D0000u;
constexpr UINT32 kAppsSmmuPageBytes = 0x1000u;
constexpr UINT32 kAppsSmmuMaxSmr = 128u;
constexpr UINT32 kAppsSmmuMaxCb = 128u;
constexpr UINT32 kAppsSmmuDefaultTlbPollTries = 10000u;
constexpr UINT32 kAppsSmmuIovaTlbiPageThreshold = 16u;

constexpr UINT32 kSmmuInvalidSlot = 0xFFFFFFFFu;
constexpr UINT32 kSmmuInvalidBank = 0xFFFFFFFFu;

/* GR0 register offsets (relative to kAppsSmmuBase). */
constexpr UINT32 kSmmuRegScr0 = 0x0000u;
constexpr UINT32 kSmmuRegAcr = 0x0010u;
constexpr UINT32 kSmmuRegIdr0 = 0x0020u;
constexpr UINT32 kSmmuRegIdr1 = 0x0024u;
constexpr UINT32 kSmmuRegIdr2 = 0x0028u;
constexpr UINT32 kSmmuRegGfsr = 0x0048u;
constexpr UINT32 kSmmuRegGfsynr0 = 0x0050u;
constexpr UINT32 kSmmuRegGfsynr1 = 0x0054u;
constexpr UINT32 kSmmuRegGfsynr2 = 0x0058u;
constexpr UINT32 kSmmuRegTlbiAllNsnh = 0x0068u; /* documented only; never used by localized TLBI */
constexpr UINT32 kSmmuRegTlbGSync = 0x0070u;
constexpr UINT32 kSmmuRegTlbGStatus = 0x0074u;
constexpr UINT32 kSmmuRegSmrBase = 0x0800u;
constexpr UINT32 kSmmuRegS2crBase = 0x0C00u;

/* GR1 register offsets (relative to kAppsSmmuBase). */
constexpr UINT32 kSmmuRegCbarBase = 0x1000u;
constexpr UINT32 kSmmuRegCbFrSynraBase = 0x1400u;
constexpr UINT32 kSmmuRegCba2rBase = 0x1800u;

inline constexpr UINT32 SmmuSmrOff(UINT32 slot) { return kSmmuRegSmrBase + 4u * slot; }
inline constexpr UINT32 SmmuS2crOff(UINT32 slot) { return kSmmuRegS2crBase + 4u * slot; }
inline constexpr UINT32 SmmuCbarOff(UINT32 bank) { return kSmmuRegCbarBase + 4u * bank; }
inline constexpr UINT32 SmmuCbFrSynraOff(UINT32 bank) { return kSmmuRegCbFrSynraBase + 4u * bank; }
inline constexpr UINT32 SmmuCba2rOff(UINT32 bank) { return kSmmuRegCba2rBase + 4u * bank; }
inline constexpr UINT32 SmmuCbPageOff(UINT32 pages, UINT32 bank)
{
    return (pages + bank) * kAppsSmmuPageBytes;
}

/* Per-context-bank register offsets (relative to SmmuCbPageOff(pages, bank)). */
constexpr UINT32 kSmmuCbSctlr = 0x0000u;
constexpr UINT32 kSmmuCbActlr = 0x0004u;
constexpr UINT32 kSmmuCbResume = 0x0008u;
constexpr UINT32 kSmmuCbTtbcr2 = 0x0010u;
constexpr UINT32 kSmmuCbTtbr0 = 0x0020u;
constexpr UINT32 kSmmuCbTtbr1 = 0x0028u;
constexpr UINT32 kSmmuCbTtbcr = 0x0030u;
constexpr UINT32 kSmmuCbMair0 = 0x0038u;
constexpr UINT32 kSmmuCbMair1 = 0x003Cu;
constexpr UINT32 kSmmuCbFsr = 0x0058u;
constexpr UINT32 kSmmuCbFar = 0x0060u;
constexpr UINT32 kSmmuCbFsynr0 = 0x0068u;
constexpr UINT32 kSmmuCbS1TlbiVa = 0x0600u;
constexpr UINT32 kSmmuCbS1TlbiAsid = 0x0610u;
constexpr UINT32 kSmmuCbS1TlbiAll = 0x0618u;
constexpr UINT32 kSmmuCbS1TlbiVal = 0x0620u;
constexpr UINT32 kSmmuCbTlbSync = 0x07F0u;
constexpr UINT32 kSmmuCbTlbStatus = 0x07F4u;

/* Bitfield definitions. */
constexpr UINT32 kSmmuScr0ClientPd = BIT(0);
constexpr UINT32 kSmmuScr0UsfCfg = BIT(10);
constexpr UINT32 kSmmuAcrCacheLock = BIT(26);

constexpr UINT32 kSmmuIdr0S1Ts = BIT(30);
constexpr UINT32 kSmmuIdr0S2Ts = BIT(29);
constexpr UINT32 kSmmuIdr0Exids = BIT(8);
constexpr UINT32 kSmmuIdr0NumSmrMask = 0xFFu;

constexpr UINT32 kSmmuIdr1PageSize64k = BIT(31);
constexpr UINT32 kSmmuIdr1NumPageNdxbShift = 28u;
constexpr UINT32 kSmmuIdr1NumPageNdxbMask = 0x7u;
constexpr UINT32 kSmmuIdr1NumS2CbShift = 16u;
constexpr UINT32 kSmmuIdr1NumS2CbMask = 0xFFu;
constexpr UINT32 kSmmuIdr1NumCbMask = 0xFFu;

constexpr UINT32 kSmmuIdr2Ptfs4K = BIT(12);
constexpr UINT32 kSmmuIdr2IasShift = 0u;
constexpr UINT32 kSmmuIdr2OasShift = 4u;
constexpr UINT32 kSmmuIdr2UbsShift = 8u;
constexpr UINT32 kSmmuIdr2AddrMask = 0xFu;

constexpr UINT32 kSmmuSmrValid = 0x80000000u;
constexpr UINT32 kSmmuSmrMaskShift = 16u;
constexpr UINT32 kSmmuSmrSidMask = 0x7FFFu;

constexpr UINT32 kSmmuS2crCbndxMask = 0xFFu;
constexpr UINT32 kSmmuS2crShcfgShift = 8u;
constexpr UINT32 kSmmuS2crShcfgMask = 0x3u;
constexpr UINT32 kSmmuS2crShcfgDefault = 0x0u;
constexpr UINT32 kSmmuS2crShcfgNsh = 0x3u;
constexpr UINT32 kSmmuS2crTypeShift = 16u;
constexpr UINT32 kSmmuS2crTypeMask = 0x3u;
constexpr UINT32 kSmmuS2crTypeTranslate = 0x0u; /* only type written on Qcom SM8250 */
constexpr UINT32 kSmmuS2crTypeBypass = 0x1u;    /* reads back as FAULT on SM8250 TZ */
constexpr UINT32 kSmmuS2crTypeFault = 0x2u;

constexpr UINT32 kSmmuCbarVmidMask = 0x000000FFu;
constexpr UINT32 kSmmuCbarTypeShift = 16u;
constexpr UINT32 kSmmuCbarTypeMask = 0x3u;
constexpr UINT32 kSmmuCbarTypeField = kSmmuCbarTypeMask << kSmmuCbarTypeShift;
constexpr UINT32 kSmmuCbarTypeS2 = 0x0u;
constexpr UINT32 kSmmuCbarTypeS1TransS2Bypass = 0x1u;
constexpr UINT32 kSmmuCbarTypeS1TransS2Fault = 0x2u;
constexpr UINT32 kSmmuCbarTypeS1TransS2Trans = 0x3u;

constexpr UINT32 kSmmuCbActlrQcomDefault = 0x00000103u; /* fdt.dts qcom,actlr for Venus/DPU */
constexpr UINT32 kSmmuCbActlrCpre = IoSmmuCbFormat::kActlrCpre; /* BIT(1), errata 841119/826419 */
constexpr UINT32 kSmmuCbFsrSs = BIT(30);
constexpr UINT32 kSmmuCbFsrFaultMask = IoSmmuCbFormat::kFsrFaultMask; /* 0xC00001FE */
constexpr UINT32 kSmmuCbResumeTerminate = 1u;
constexpr UINT32 kSmmuCbTlbStatusActive = BIT(0);
constexpr UINT64 kSmmuCbTtbr0CheckMask8 = 0x00FFFFFFFFFFFFF000ULL;
constexpr UINT64 kSmmuCbTtbr0CheckMask16 = 0xFFFFFFFFFFFFF000ULL;

/* ============================================================================================
 * 2. Pure Helpers: Stream Overlap & Address-Width Decode
 * ============================================================================================ */

/* Returns TRUE iff ARM SMMUv2 stream match pairs (sidA, maskA) and (sidB, maskB) match at
 * least one common 15-bit StreamID. */
inline constexpr BOOL QcomSmmuStreamsOverlap(UINT16 sidA, UINT16 maskA,
                                             UINT16 sidB, UINT16 maskB)
{
    return ((((UINT32)(sidA ^ sidB) & kSmmuSmrSidMask) &
             ~(((UINT32)maskA | (UINT32)maskB) & kSmmuSmrSidMask)) == 0u)
               ? TRUE
               : FALSE;
}

/* Returns TRUE iff ARM SMMUv2 stream match pair (coverSid, coverMask) matches EVERY 15-bit
 * StreamID matched by (sid, mask). */
inline constexpr BOOL QcomSmmuStreamCovers(UINT16 coverSid, UINT16 coverMask,
                                           UINT16 sid, UINT16 mask)
{
    const UINT32 cm = (UINT32)coverMask & kSmmuSmrSidMask;
    const UINT32 rm = (UINT32)mask & kSmmuSmrSidMask;
    return (((rm & ~cm) == 0u) &&
            ((((UINT32)(coverSid ^ sid) & kSmmuSmrSidMask) & ~cm) == 0u))
               ? TRUE
               : FALSE;
}

/* ARM SMMUv2 IDR2 IAS/OAS/UBS 4-bit encoding -> address bit width (0 if reserved). */
inline constexpr UINT32 QcomSmmuAddressBits(UINT32 code)
{
    switch (code & kSmmuIdr2AddrMask) {
    case 0u: return 32u;
    case 1u: return 36u;
    case 2u: return 40u;
    case 3u: return 42u;
    case 4u: return 44u;
    case 5u: return 48u;
    default: return 0u;
    }
}

/* Returns TRUE iff [dmaBase, dmaBase + dmaBytes) fits within all three IDR2 hardware widths
 * (IAS, OAS, UBS). */
inline constexpr BOOL QcomSmmuDmaFitsIdr2(UINT32 idr2, UINT64 dmaBase, UINT64 dmaBytes)
{
    if (dmaBytes == 0ull) return FALSE;
    for (UINT32 shift = 0u; shift <= 8u; shift += 4u) {
        const UINT32 bits = QcomSmmuAddressBits((idr2 >> shift) & kSmmuIdr2AddrMask);
        if (bits == 0u) return FALSE;
        const UINT64 limit = 1ULL << bits;
        if (dmaBase >= limit || dmaBytes > (limit - dmaBase)) return FALSE;
    }
    return TRUE;
}

/* ============================================================================================
 * 3. Ownership, Status & Diagnostic Types
 * ============================================================================================ */

enum class QcomSmmuOwner : UINT8 {
    Free = 0,
    Bootloader = 1,
    Usb = 2,
    Audio = 3,
    Ufs = 4,
    Wifi = 5,
    Video = 6,
    Dpu = 7,
    SharedBypass = 8,
    Other = 9,
};

const CHAR8 *QcomSmmuOwnerName(QcomSmmuOwner owner);

enum class QcomSmmuStatus : INT32 {
    Ok = 0,
    Argument,           /* null output, misaligned rootPa, invalid owner/range */
    NoWindow,           /* MMIO map failed or no host IO bound */
    UnsupportedGeom,    /* IDR0/IDR1/IDR2 failed capability or geometry bounds */
    ClientPd,           /* sCR0.CLIENTPD is set (SMMU globally disabled) */
    CacheLock,          /* ACR.CACHE_LOCK set and refused to clear */
    AddressWidth,       /* DMA range exceeds IDR2 IAS/OAS/UBS address width */
    StreamConflict,     /* requested (sid, mask) overlaps an existing valid SMR */
    NoFreeSmr,          /* all SMR slots occupied */
    NoFreeBank,         /* no free non-reserved, non-immutable, non-busy CB bank */
    BusyBank,           /* bypass bank is translating (SCTLR.M == 1) with no safe fallback */
    ReadbackMismatch,   /* register write failed readback verification (rolled back) */
    TlbSyncTimeout,     /* CB_TLBSTATUS.SACTIVE remained set after poll budget */
    ImmutableProtected, /* refused attempt to modify an immutable bootloader handoff SMR/CB */
    InvalidHandle,      /* handle is inactive, out of range, or owner mismatch */
    NotFound,           /* requested stream/entry not present */
};

const CHAR8 *QcomSmmuStatusName(QcomSmmuStatus status);

enum class QcomSmmuFailStage : UINT8 {
    None = 0,
    Adopt,
    StreamCheck,
    AllocSmr,
    AllocBank,
    PrepareBypassBank,
    WriteCb,
    PreEnableVerify,
    EnableSctlr,
    ClearActlrCpre,
    TlbSync,
    PostEnableVerify,
    WriteS2cr,
    WriteSmr,
};

enum class QcomSmmuCbReg : UINT32 {
    None = 0xFFFFFFFFu,
    Cba2r = 0u,
    Cbar = 1u,
    Ttbcr2 = 2u,
    Ttbcr = 3u,
    Ttbr0 = 4u,
    Mair0 = 5u,
    Actlr = 6u,
    Sctlr = 7u,
    S2cr = 8u,
    Smr = 9u,
};

/* Pure injectable MMIO callbacks for host tests. If rd64/wr64 are nullptr, 64-bit register
 * accesses are automatically composed from rd32/wr32 (hi32 written before lo32). */
struct QcomAppsSmmuIo {
    VOID *ctx = nullptr;
    UINT32 (*rd32)(VOID *ctx, UINT32 offset) = nullptr;
    VOID (*wr32)(VOID *ctx, UINT32 offset, UINT32 value) = nullptr;
    UINT64 (*rd64)(VOID *ctx, UINT32 offset) = nullptr;
    VOID (*wr64)(VOID *ctx, UINT32 offset, UINT64 value) = nullptr;
};

/* ============================================================================================
 * 4. Request & Handle Structures
 * ============================================================================================ */

struct QcomSmmuBypassReq {
    QcomSmmuOwner owner = QcomSmmuOwner::Other;
    UINT16 streamId = 0u;
    UINT16 streamMask = 0u;
    UINT64 dmaBase = 0ull;  /* optional: checked against IDR2 widths when dmaBytes != 0 */
    UINT64 dmaBytes = 0ull;
    UINT32 s2crShcfg = kSmmuS2crShcfgDefault; /* 0 matches USB/UFS/Audio/sheng bypass */
    BOOL keepIfTranslating = FALSE;           /* USB/Audio: keep live firmware translation intact */
    BOOL allowReleaseFirmwareExact = FALSE;   /* UFS: release stale mask==0 Bootloader SMR first */
    BOOL forceQuiescedFirmwareRelease = FALSE;/* with allowReleaseFirmwareExact: allow immutable exact SMR release when device queue is quiesced (old CB untouched) */
    BOOL preferHighSmr = FALSE;
    BOOL clearCacheLockIfSet = TRUE;
    BOOL keepIfFirmwareBypass = FALSE;        /* USB: keep live firmware S1-off/S2-bypass CB intact */
};

struct QcomSmmuBypassHandle {
    BOOL active = FALSE;
    QcomSmmuOwner owner = QcomSmmuOwner::Free;
    UINT32 slot = kSmmuInvalidSlot;
    UINT32 bank = kSmmuInvalidBank;
    UINT16 streamId = 0u;
    UINT16 streamMask = 0u;

    /* Outcome flags. */
    BOOL reused = FALSE;
    BOOL keptFirmware = FALSE;
    BOOL releasedFirmwareExact = FALSE;
    BOOL bankWasReady = FALSE;
    BOOL wroteBank = FALSE;
    BOOL createdSmr = FALSE;

    /* Current & saved state for DetachBypass() handover/restore. */
    UINT32 smr = 0u;
    UINT32 s2cr = 0u;
    UINT32 savedSmr = 0u;
    UINT32 savedS2cr = 0u;
    UINT32 savedBankSctlr = 0u;
    UINT32 savedBankCba2r = 0u;
    UINT32 savedBankCbar = 0u;

    /* Failure diagnostics (populated on non-Ok status). */
    QcomSmmuStatus status = QcomSmmuStatus::Ok;
    QcomSmmuFailStage failStage = QcomSmmuFailStage::None;
    QcomSmmuCbReg failReg = QcomSmmuCbReg::None;
    UINT32 wroteVal = 0u;
    UINT32 readVal = 0u;
    UINT32 conflictSlot = kSmmuInvalidSlot;
    UINT32 conflictSmr = 0u;
    UINT32 conflictS2cr = 0u;
};

struct QcomSmmuTranslateReq {
    QcomSmmuOwner owner = QcomSmmuOwner::Other;
    UINT16 streamId = 0u;
    UINT16 streamMask = 0u;
    UINT64 rootPa = 0ull;
    UINT16 asid = 0u; /* 0 => auto-assign unique ASID = static_cast<UINT16>(bank) */
    UINT32 cbar = IoSmmuCbFormat::kCbarStage1Bypass;   /* 0x0001F300 */
    UINT32 cba2r = IoSmmuCbFormat::kCba2rVa64;         /* 0x00000001 */
    UINT32 ttbcr2 = IoSmmuCbFormat::kTtbcr2Asid16Ps36; /* 0x00038011 (36-bit OAS, AS=1, SEP=7) */
    UINT32 ttbcr = IoSmmuCbFormat::kTtbcrVa32;         /* 0x80802020 (T0SZ=32, 4K, EPD1=1) */
    UINT32 mair0 = IoSmmuCbFormat::kMair0Default;      /* 0x0000FF44 */
    UINT32 mair1 = IoSmmuCbFormat::kMair1Default;      /* 0x00000000 */
    UINT32 sctlr = IoSmmuCbFormat::kSctlrStage1Enable; /* 0x00001167 */
    UINT32 actlr = kSmmuCbActlrQcomDefault;            /* 0x00000103 (written when writeActlr) */
    UINT32 s2crShcfg = kSmmuS2crShcfgNsh;              /* 3 = NSH */
    UINT32 tlbPollTries = kAppsSmmuDefaultTlbPollTries;
    BOOL writeActlr = FALSE;                           /* write CB_ACTLR = actlr before SCTLR.M=1 */
    BOOL clearActlrCpreAfterEnable = FALSE;            /* MMU-500 errata 841119/826419: clear BIT(1) */
    BOOL adoptExistingIfNonTranslating = FALSE;        /* DPU warm-boot adopt if CBAR.TYPE=1, M=0 */
    BOOL preferHighSmr = FALSE;
    BOOL preferHighBank = TRUE;                        /* highest free CB (skipping bypassBank_) */
    BOOL clearCacheLockIfSet = TRUE;
    /* Optional custom readback check masks (0 => canonical SM8250 MMU-500 rules). */
    UINT32 cbarCheckMask = 0u;
    UINT32 ttbcrCheckMask = 0u;
    UINT32 sctlrCheckMask = 0u;
};

struct QcomSmmuTranslateHandle {
    BOOL active = FALSE;
    QcomSmmuOwner owner = QcomSmmuOwner::Free;
    UINT32 slot = kSmmuInvalidSlot;
    UINT32 bank = kSmmuInvalidBank;
    UINT16 asid = 0u;
    UINT16 streamId = 0u;
    UINT16 streamMask = 0u;
    UINT32 cbPageOff = 0u;
    UINT32 tlbPollTries = kAppsSmmuDefaultTlbPollTries;
    BOOL adoptedExisting = FALSE;

    /* Live programmed register snapshot. */
    UINT32 smr = 0u;
    UINT32 s2cr = 0u;
    UINT32 cbfrsynra = 0u;
    UINT32 actlrReadback = 0u;
    UINT32 toleratedMask = 0u;

    /* Saved prior registers for DestroyTranslateDomain() restore. */
    UINT32 priorSmr = 0u;
    UINT32 priorS2cr = 0u;
    UINT32 priorSctlr = 0u;
    UINT32 priorActlr = 0u;
    UINT32 priorCbar = 0u;
    UINT32 priorCba2r = 0u;
    UINT32 priorTtbcr2 = 0u;
    UINT32 priorTtbcr = 0u;
    UINT64 priorTtbr0 = 0ull;
    UINT64 priorTtbr1 = 0ull;
    UINT32 priorMair0 = 0u;
    UINT32 priorMair1 = 0u;
    BOOL wroteActlr = FALSE;
    BOOL wroteCbar = FALSE;

    /* Failure diagnostics (populated on non-Ok status). */
    QcomSmmuStatus status = QcomSmmuStatus::Ok;
    QcomSmmuFailStage failStage = QcomSmmuFailStage::None;
    QcomSmmuCbReg failReg = QcomSmmuCbReg::None;
    UINT32 wroteVal = 0u;
    UINT32 readVal = 0u;
    UINT32 conflictSlot = kSmmuInvalidSlot;
    UINT32 conflictSmr = 0u;
    UINT32 conflictS2cr = 0u;
};

/* ============================================================================================
 * 5. Diagnostic & Snapshot Structures
 * ============================================================================================ */

struct QcomSmmuFaultDiag {
    UINT32 bank = kSmmuInvalidBank;
    UINT32 slot = kSmmuInvalidSlot;
    UINT16 asid = 0u;
    UINT32 cbFsr = 0u;
    UINT64 cbFar = 0ull;
    UINT32 cbFsynr0 = 0u;
    UINT32 cbSctlr = 0u;
    UINT32 cbActlr = 0u;
    UINT32 cbfrsynra = 0u;
    UINT32 gr0Gfsr = 0u;
    UINT32 gr0Gfsynr0 = 0u;
    UINT32 gr0Gfsynr1 = 0u;
    UINT32 gr0Gfsynr2 = 0u;
    UINT32 smrVal = 0u;
    UINT32 s2crVal = 0u;
};

struct QcomSmmuGeometry {
    BOOL adopted = FALSE;
    UINT32 scr0 = 0u;
    UINT32 acr = 0u;
    UINT32 idr0 = 0u;
    UINT32 idr1 = 0u;
    UINT32 idr2 = 0u;
    UINT32 numSmr = 0u;
    UINT32 numCb = 0u;
    UINT32 pages = 0u;
    UINT32 cbBaseOff = 0u;
    UINT32 bypassBank = kSmmuInvalidBank;
    UINT32 bypassRefCount = 0u;
    UINT32 iasBits = 0u;
    UINT32 oasBits = 0u;
    UINT32 ubsBits = 0u;
};

struct QcomSmmuSmrInfo {
    UINT32 slot = kSmmuInvalidSlot;
    BOOL valid = FALSE;
    UINT16 sid = 0u;
    UINT16 mask = 0u;
    UINT32 smr = 0u;
    UINT32 s2cr = 0u;
    UINT8 cb = 0u;
    QcomSmmuOwner owner = QcomSmmuOwner::Free;
    BOOL immutable = FALSE;
    UINT16 attachCount = 0u;
};

struct QcomSmmuCbInfo {
    UINT32 bank = kSmmuInvalidBank;
    UINT32 cbar = 0u;
    UINT32 cba2r = 0u;
    UINT32 sctlr = 0u;
    UINT32 fsr = 0u;
    UINT64 ttbr0 = 0ull;
    QcomSmmuOwner owner = QcomSmmuOwner::Free;
    BOOL immutable = FALSE;
    UINT16 refCount = 0u;
    BOOL s2crReferenced = FALSE;
};

struct QcomSmmuSnapshot {
    QcomSmmuGeometry geom{};
    UINT32 gfsr = 0u;
    UINT32 gfsynr0 = 0u;
    UINT32 gfsynr1 = 0u;
    UINT32 gfsynr2 = 0u;
    UINT32 validSmrCount = 0u;
    UINT32 immutableSmrCount = 0u;
    UINT32 immutableCbCount = 0u;
    QcomSmmuSmrInfo smrs[kAppsSmmuMaxSmr]{};
    QcomSmmuCbInfo cbs[kAppsSmmuMaxCb]{};
};

/* ============================================================================================
 * 6. Single-Authority Controller API
 * ============================================================================================ */

class QcomAppsSmmu {
public:
    /* Idempotent read-only hardware discovery & shadow-table adoption (R2). */
    static QcomSmmuStatus Adopt();

    /* Shared bypass stream management (I-3, D1-1, D1-2). */
    static QcomSmmuStatus AttachBypass(const QcomSmmuBypassReq &req, QcomSmmuBypassHandle *out);
    static QcomSmmuStatus DetachBypass(QcomSmmuBypassHandle *h);

    /* Stage-1 translating domain lifecycle (fresh or warm-boot adopt). */
    static QcomSmmuStatus CreateTranslateDomain(const QcomSmmuTranslateReq &req,
                                                QcomSmmuTranslateHandle *out);
    static QcomSmmuStatus DestroyTranslateDomain(QcomSmmuTranslateHandle *h);

    /* Strictly per-bank localized TLB invalidation (fixes D1-3; never touches GR0_TLBIALLNSNH). */
    static QcomSmmuStatus InvalidateDomainTlb(const QcomSmmuTranslateHandle &h);
    static QcomSmmuStatus InvalidateDomainIova(const QcomSmmuTranslateHandle &h, UINT64 iova,
                                               UINT64 bytes, BOOL leafOnly = TRUE);

    /* Fault diagnostics & clearing. */
    static QcomSmmuStatus ReadFaultDiag(const QcomSmmuTranslateHandle &h,
                                        QcomSmmuFaultDiag *out);
    static QcomSmmuStatus ClearFault(const QcomSmmuTranslateHandle &h,
                                     UINT32 *outPriorFsr = nullptr);

    /* Read-only geometry, snapshot & lightweight query helpers for console/diagnostics. */
    static QcomSmmuStatus GetGeometry(QcomSmmuGeometry *out);
    static QcomSmmuStatus ReadSnapshot(QcomSmmuSnapshot *out);
    static QcomSmmuStatus ReadSmrInfo(UINT32 slot, QcomSmmuSmrInfo *out);
    static QcomSmmuStatus ReadCbInfo(UINT32 bank, QcomSmmuCbInfo *out);
    static QcomSmmuStatus FindStream(UINT16 sid, QcomSmmuSmrInfo *outSmr,
                                     QcomSmmuCbInfo *outCb = nullptr);
    static QcomSmmuStatus ReadReg32(UINT32 off, UINT32 *out);

#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
    /* Host test backend injection & complete shadow-state reset (never in production kernel). */
    static QcomSmmuStatus BindHostIo(const QcomAppsSmmuIo *io);
    static VOID ResetForTest();
#endif
};

} /* namespace dagu_qcom */

#endif /* DAGU_QCOM_APPS_SMMU_H */

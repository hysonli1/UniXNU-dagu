/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* ARMv8 4 KiB 3-level LPAE Stage-1 page-table format, reusable engine, and read-budgeted
 * physical graph auditor for SM8250 ("kona", dagu).
 *
 * Pure freestanding C++: zero IOKit, zero MMIO, zero DebugUtil, zero STL, zero static
 * constructors. Compiles identically under XNU (-mkernel -nostdlibinc -fno-exceptions -fno-rtti)
 * and macOS host tests.
 *
 * Unifies the Stage-1 4K LPAE format shared across GPU (A650), Video (IRIS2/Venus), WiFi
 * (WCN/PCIe), and Display (DPU), while exposing the three GPU extension hooks needed by
 * A650SmmuPageTable (shared L1 subtrees, 2 MiB L2 blocks, deferred post-TLBI L3 reclaim) and
 * enforcing the I-1 safety invariants absorbed from UniXNU/kits/ArmSmmu4K:
 *   - Failure poisoning (poisoned_): any unrecoverable mid-operation error locks out further
 *     Map/Unmap calls with IoSmmuStatus::Poisoned until Reset()/Free(); clean Pass-1 OOM rolls
 *     back newly allocated empty tables without poisoning.
 *   - Table-pool physical range guard (SetPoolRange/AddPoolRange): refuses any Map/MapScatter
 *     whose target PA overlaps the page-table pool (or owned root/L2 table pages).
 *   - Read-budgeted physical page-table graph auditor (IoSmmuAudit): detects budget overrun,
 *     misalignment, OA overflow, cycles (e.g. L1[0]=self), table-pool aliasing, and illegal
 *     descriptor encodings (L1 block when disallowed, L3 0b01 reserved, non-zero out-of-range
 *     L1 entries, non-zero invalid descriptors).
 */
#ifndef DAGU_QCOM_IO_SMMU_PGTABLE_H
#define DAGU_QCOM_IO_SMMU_PGTABLE_H

#include "types.h"

#ifndef TRUE
#define TRUE ((BOOL)1)
#endif
#ifndef FALSE
#define FALSE ((BOOL)0)
#endif

namespace dagu_qcom {

/* ============================================================================================
 * 1. Status Codes
 * ============================================================================================ */
enum class IoSmmuStatus : INT32 {
    Ok = 0,
    Argument,        /* null pointer, unaligned addr/size, zero length, invalid config bits */
    NotAllocated,    /* root L1 table not allocated yet */
    OutOfMemory,     /* page allocator or metadata growth failed */
    SlotFull,        /* L2 or L3 slot capacity limit reached */
    SharedProtected, /* attempted Map/Unmap/EnsureL2/Reclaim on a BindSharedL1 slot */
    PoolOverlap,     /* target PA overlaps a protected table-pool range or owned table page */
    AddressRange,    /* IOVA exceeds inputBits or PA exceeds outputBits */
    Poisoned,        /* table poisoned by an unrecoverable partial write; call Reset()/Free() */
    IoError,         /* audit read callback failed */
    BudgetExceeded,  /* audit exceeded maxTableReads (or visited-table tracking capacity) */
    BadAlignment,    /* audit found misaligned table/block/page PA or non-zero table lower bits */
    OutputRange,     /* audit found output PA >= (1 << outputBits) or non-zero RES0 [51:48] */
    CycleDetected,   /* audit found self-referential or cyclic table pointer (e.g. l1[0]=self) */
    TableAlias,      /* audit found duplicate table ref or leaf aliasing a table page / pool */
    InvalidDesc,     /* audit found illegal descriptor encoding (L1 block, L3 0b01, etc.) */
};

/* Human-readable name for logs and diagnostics. Never returns nullptr. */
const CHAR8 *IoSmmuStatusName(IoSmmuStatus status);

/* ============================================================================================
 * 2. Pure ARMv8 4 KiB 3-Level LPAE Stage-1 Geometry, Bits, Presets & Descriptor Primitives
 * ============================================================================================ */

constexpr UINT64 kPageBytes = 0x1000ull;                /* 4 KiB L3 page / table granule */
constexpr UINT64 kPageMask = kPageBytes - 1ull;         /* 0xFFF */
constexpr UINT32 kPageShift = 12u;

constexpr UINT64 kBlockBytes = 0x200000ull;             /* 2 MiB L2 block granule */
constexpr UINT64 kBlockMask = kBlockBytes - 1ull;       /* 0x1FFFFF */
constexpr UINT32 kBlockShift = 21u;

constexpr UINT64 kL1SpanBytes = 0x40000000ull;          /* 1 GiB L1 entry span */
constexpr UINT32 kL1Shift = 30u;

constexpr UINT32 kEntriesPerTable = 512u;               /* 4096 / 8 descriptors per table */
constexpr UINT32 kIndexMask = 0x1FFu;                   /* 9 bits per level */

/* Output address masks (ARMv8 48-bit LPAE):
 *   [47:12] for 4 KiB page / table descriptor
 *   [47:21] for 2 MiB L2 block descriptor
 *   [47:30] for 1 GiB L1 block descriptor */
constexpr UINT64 kPaMask = 0x0000FFFFFFFFF000ull;
constexpr UINT64 kBlockPaMask = 0x0000FFFFFFE00000ull;
constexpr UINT64 kL1BlockPaMask = 0x0000FFFFC0000000ull;

/* Descriptor type bits [1:0] and attribute/reserved masks. */
constexpr UINT64 kDescTypeMask = 0x3ull;
constexpr UINT64 kDescTypeInvalid = 0x0ull;
constexpr UINT64 kDescTypeBlock = 0x1ull;               /* 0b01: L1/L2 block (RESERVED at L3) */
constexpr UINT64 kDescTypeTable = 0x3ull;               /* 0b11: L1/L2 next-level table */
constexpr UINT64 kDescTypePage = 0x3ull;                /* 0b11: L3 4 KiB page leaf */
constexpr UINT64 kDescReservedHiMask = 0x000F000000000000ull; /* [51:48] RES0 in 48-bit OA */
constexpr UINT64 kLeafLowerAttrMask = 0x0000000000000FFCull;  /* [11:2] */
constexpr UINT64 kLeafUpperAttrMask = 0xFFF0000000000000ull;  /* [63:52] */
constexpr UINT64 kLeafAttrMask = kLeafUpperAttrMask | kLeafLowerAttrMask;

/* Index extraction for 4 KiB granule, 3-level walk (32..39-bit IA). */
inline constexpr UINT32 L1Index(UINT64 iova)
{
    return (UINT32)((iova >> kL1Shift) & (UINT64)kIndexMask);
}

inline constexpr UINT32 L2Index(UINT64 iova)
{
    return (UINT32)((iova >> kBlockShift) & (UINT64)kIndexMask);
}

inline constexpr UINT32 L3Index(UINT64 iova)
{
    return (UINT32)((iova >> kPageShift) & (UINT64)kIndexMask);
}

/* Combined (L1, L2) 2 MiB slot key for 3-level addressing (VA[38:21]). */
inline constexpr UINT32 L2Key(UINT64 iova)
{
    return (UINT32)((iova >> kBlockShift) & 0x3FFFFull);
}

/* Number of active L1 root entries for a 3-level 4K stage-1 table of `inputBits` (31..39):
 *   32-bit IA (T0SZ=32):   4 entries (4 GiB)
 *   36-bit IA (T0SZ=28):  64 entries (64 GiB)
 *   39-bit IA (T0SZ=25): 512 entries (512 GiB) */
inline constexpr UINT32 L1EntriesForInputBits(UINT32 inputBits)
{
    return (inputBits > kL1Shift && inputBits <= 39u) ? (1u << (inputBits - kL1Shift)) : 0u;
}

/* ---- Standard ARMv8 Stage-1 Leaf Attribute Bit Constants ---- */
constexpr UINT64 kLeafValid = BIT64(0);                 /* 0x001: valid descriptor */
constexpr UINT64 kLeafBlock = 0x1ull;                   /* 0b01: L2 2 MiB block */
constexpr UINT64 kLeafPage = 0x3ull;                    /* 0b11: L3 4 KiB page */
constexpr UINT64 kLeafTable = 0x3ull;                   /* 0b11: L1/L2 table pointer */

constexpr UINT32 kLeafAttrIdxShift = 2u;
constexpr UINT64 kLeafAttrIdxMask = 0x7ull << kLeafAttrIdxShift;
inline constexpr UINT64 kLeafAttrIdx(UINT32 n)
{
    return ((UINT64)(n & 7u) << kLeafAttrIdxShift);
}

constexpr UINT64 kLeafNs = BIT64(5);                    /* 0x020: Non-Secure (S1 secure bank) */

constexpr UINT32 kLeafApShift = 6u;
constexpr UINT64 kLeafApMask = 0x3ull << kLeafApShift;
constexpr UINT64 kLeafApRwPriv = 0x0ull << kLeafApShift;   /* 0x000: EL1 RW, EL0 none */
constexpr UINT64 kLeafApRwUnpriv = 0x1ull << kLeafApShift; /* 0x040: EL1/EL0 RW */
constexpr UINT64 kLeafApRoPriv = 0x2ull << kLeafApShift;   /* 0x080: EL1 RO, EL0 none */
constexpr UINT64 kLeafApRoUnpriv = 0x3ull << kLeafApShift; /* 0x0C0: EL1/EL0 RO */

constexpr UINT32 kLeafShShift = 8u;
constexpr UINT64 kLeafShMask = 0x3ull << kLeafShShift;
constexpr UINT64 kLeafShNon = 0x0ull << kLeafShShift;   /* 0x000: Non-Shareable */
constexpr UINT64 kLeafShOuter = 0x2ull << kLeafShShift; /* 0x200: Outer-Shareable */
constexpr UINT64 kLeafShInner = 0x3ull << kLeafShShift; /* 0x300: Inner-Shareable */

constexpr UINT64 kLeafAf = BIT64(10);                   /* 0x400: Access Flag */
constexpr UINT64 kLeafNg = BIT64(11);                   /* 0x800: Non-Global (ASID-tagged) */
constexpr UINT64 kLeafPxn = BIT64(53);                  /* Privileged Execute-Never */
constexpr UINT64 kLeafUxn = BIT64(54);                  /* Unprivileged Execute-Never */
constexpr UINT64 kLeafXn = kLeafPxn | kLeafUxn;         /* Non-executable (PXN | UXN) */

/* ---- Canonical SM8250 Stage-1 Leaf Attribute Presets ----
 * Verified against A650SmmuPageTable.h, Iris2Smmu.h, DaguWifiBoard.h, NativeUfs.cpp, and
 * ArmSmmu4K.c (with MAIR0 = 0x0000FF44: Attr0 = 0x44 Normal NC, Attr1 = 0xFF Normal WB-RWA,
 * Attr2 = 0x00 Device-nGnRnE). */

/* 0xE43: AF | SH_OUTER | nG | AP_RW_UNPRIV | AttrIdx0(NC) | PAGE (executable).
 * Proven across GPU CP (A650), Video Venus (IRIS2), and WiFi (WCN). */
constexpr UINT64 kLeafGpuUnpriv =
    kLeafPage | kLeafApRwUnpriv | kLeafShOuter | kLeafAf | kLeafNg;

/* 0xE03: AF | SH_OUTER | nG | AP_RW_PRIV | AttrIdx0(NC) | PAGE (executable).
 * Proven on GPU GMU (CB1). */
constexpr UINT64 kLeafGpuPriv =
    kLeafPage | kLeafApRwPriv | kLeafShOuter | kLeafAf | kLeafNg;

/* 0xF47: AF | SH_INNER | nG | AP_RW_UNPRIV | AttrIdx1(WB-RWA) | PAGE (executable).
 * GPU coherent/cached BO mapping (GAP-10). */
constexpr UINT64 kLeafGpuUnprivWbInner =
    kLeafPage | kLeafAttrIdx(1u) | kLeafApRwUnpriv | kLeafShInner | kLeafAf | kLeafNg;

/* Non-executable variants (PXN | UXN). */
constexpr UINT64 kLeafGpuPrivNonExec = kLeafGpuPriv | kLeafXn;
constexpr UINT64 kLeafGpuUnprivNonExec = kLeafGpuUnpriv | kLeafXn;

/* Apps SMMU global normal presets:
 *   0x743: AF | SH_INNER | AP_RW_UNPRIV | AttrIdx0 | PAGE
 *   0x703: AF | SH_INNER | AP_RW_PRIV   | AttrIdx0 | PAGE */
constexpr UINT64 kLeafAppsNormalUnpriv =
    kLeafPage | kLeafApRwUnpriv | kLeafShInner | kLeafAf;
constexpr UINT64 kLeafAppsNormalPriv =
    kLeafPage | kLeafApRwPriv | kLeafShInner | kLeafAf;
constexpr UINT64 kLeafAppsNormalUnprivNx = kLeafAppsNormalUnpriv | kLeafXn;
constexpr UINT64 kLeafAppsNormalPrivNx = kLeafAppsNormalPriv | kLeafXn;

/* Apps SMMU device presets (AttrIdx2 = 0x00 Device-nGnRnE, non-executable). */
constexpr UINT64 kLeafAppsDevicePrivNx =
    kLeafPage | kLeafAttrIdx(2u) | kLeafApRwPriv | kLeafShOuter | kLeafAf | kLeafXn;
constexpr UINT64 kLeafAppsDeviceUnprivNx =
    kLeafPage | kLeafAttrIdx(2u) | kLeafApRwUnpriv | kLeafShOuter | kLeafAf | kLeafXn;

/* 0x443: DPU non-shareable NC unprivileged leaf (NativeUfs.cpp DPU table). */
constexpr UINT64 kLeafDpuUnprivNc =
    kLeafPage | kLeafApRwUnpriv | kLeafShNon | kLeafAf;

/* Parameterised unprivileged Stage-1 leaf (matches A650SmmuPageTable::LeafUnprivFor):
 *   writeback=0 -> AttrIdx0 (0x44 Normal NC), writeback=1 -> AttrIdx1 (0xFF Normal WB-RWA)
 *   shareability -> SH[9:8] (2=Outer, 3=Inner)
 *   LeafUnprivAttrs(0, 2) == 0xE43, LeafUnprivAttrs(1, 3) == 0xF47. */
inline constexpr UINT64 LeafUnprivAttrs(UINT32 writeback, UINT32 shareability)
{
    return kLeafPage | kLeafAttrIdx(writeback ? 1u : 0u) | kLeafApRwUnpriv |
           (((UINT64)(shareability & 3u)) << kLeafShShift) | kLeafAf | kLeafNg;
}

/* ---- Descriptor Builders & Decoders ---- */

/* L1/L2 next-level table descriptor: PA[47:12] | 0b11. */
inline constexpr UINT64 MakeTableDesc(UINT64 childPa)
{
    return (childPa & kPaMask) | kDescTypeTable;
}

/* L3 4 KiB page leaf descriptor: PA[47:12] | attrs | 0b11. */
inline constexpr UINT64 MakePageLeafDesc(UINT64 pa, UINT64 attrBits)
{
    return (pa & kPaMask) | (attrBits & ~kPaMask) | kDescTypePage;
}

/* L2 2 MiB block leaf descriptor: PA[47:21] | (attrs with bit 1 cleared) | 0b01. */
inline constexpr UINT64 MakeBlock2MDesc(UINT64 pa, UINT64 attrBits)
{
    return (pa & kBlockPaMask) | ((attrBits & ~kPaMask) & ~2ull) | kDescTypeBlock;
}

/* Extract equivalent 4 KiB L3 leaf attributes from a 2 MiB L2 block descriptor
 * (preserves both lower [11:2] and upper [63:52] attributes, switching 0b01 -> 0b11). */
inline constexpr UINT64 BlockDescToPageAttrs(UINT64 blockDesc)
{
    return (blockDesc & kLeafAttrMask) | kDescTypePage;
}

inline constexpr BOOL IsValidDesc(UINT64 desc)
{
    return (desc & kLeafValid) != 0ull ? TRUE : FALSE;
}

inline constexpr BOOL IsTableDesc(UINT64 desc)
{
    return (desc & kDescTypeMask) == kDescTypeTable ? TRUE : FALSE;
}

inline constexpr BOOL IsBlockDesc(UINT64 desc)
{
    return (desc & kDescTypeMask) == kDescTypeBlock ? TRUE : FALSE;
}

inline constexpr BOOL IsPageDesc(UINT64 desc)
{
    return (desc & kDescTypeMask) == kDescTypePage ? TRUE : FALSE;
}

/* Extract output physical address from a valid descriptor:
 *   - block (0b01): PA[47:21] (2 MiB block base)
 *   - table/page (0b11): PA[47:12] (4 KiB table or page base)
 *   - invalid: 0 */
inline constexpr UINT64 DescOutputPa(UINT64 desc)
{
    return IsBlockDesc(desc) ? (desc & kBlockPaMask)
                             : (IsTableDesc(desc) ? (desc & kPaMask) : 0ull);
}

/* ============================================================================================
 * 3. Canonical SM8250 Stage-1 Context-Bank Register Profile (IoSmmuCbFormat)
 *
 * Cross-verified bit-for-bit against:
 *   - package/drivers/Adreno650/include/A650SmmuRegs.h & kernel/smmu/A650Smmu.cpp (GPU SMMU 0x03DA0000)
 *   - package/drivers/Video/core/Iris2Smmu.h (apps_smmu 0x15000000, Venus)
 *   - package/drivers/Wifi/DaguWifiBoard.h (apps_smmu 0x15000000, WCN)
 *   - package/NativeUfs-dagu/SmmuTakeover.h & NativeUfs.cpp (apps_smmu, UFS/DPU)
 *   - ../UniXNU/kits/ArmSmmu4K/ArmSmmu4K.c (MAIR 0xFF44)
 * ============================================================================================ */
struct IoSmmuCbFormat {
    /* GR1 CBAR(n) (+0x1000 + 4n) and CBA2R(n) (+0x1800 + 4n):
     *   kCbarBypass       = 0x00010000: TYPE[17:16]=1 (S1_TRANS_S2_BYPASS), MEMATTR=0, VMID=0
     *   kCbarStage1Bypass = 0x0001F300: TYPE[17:16]=1 (S1_TRANS_S2_BYPASS),
     *                                   MEMATTR[15:12]=0xF (Normal WB-WA on S2 bypass),
     *                                   BPSHCFG[9:8]=3 (Non-Shareable), VMID[7:0]=0
     *   kCba2rVa64        = 0x00000001: VA64[0]=1 (AArch64 translation table format) */
    static constexpr UINT32 kCbarBypass = 0x00010000u;
    static constexpr UINT32 kCbarStage1Bypass = 0x0001F300u;
    static constexpr UINT32 kCba2rVa64 = 0x00000001u;

    /* CBn_TTBCR2 / CBn_TCR2 (+0x10):
     *   [2:0]   PASIZE : 0=32b, 1=36b, 2=40b, 3=42b, 4=44b, 5=48b
     *   [4]     AS     : 1 = 16-bit ASID (0 = 8-bit ASID)
     *   [6:5]   TBI0/1 : top-byte ignore (SM8250 MMU-500 may read back 1 when written 0, int-008)
     *   [17:15] SEP    : 7 = sign-extend from upstream address size
     *   0x00038011     = SEP(7<<15) | AS(1<<4) | PASIZE(1 = 36-bit OAS)
     *   0x00038005     = SEP(7<<15) | PASIZE(5 = 48-bit OAS, 8-bit ASID; DPU) */
    static constexpr UINT32 kTtbcr2Pasize32 = 0u;
    static constexpr UINT32 kTtbcr2Pasize36 = 1u;
    static constexpr UINT32 kTtbcr2Pasize40 = 2u;
    static constexpr UINT32 kTtbcr2Pasize42 = 3u;
    static constexpr UINT32 kTtbcr2Pasize44 = 4u;
    static constexpr UINT32 kTtbcr2Pasize48 = 5u;
    static constexpr UINT32 kTtbcr2Asid16 = BIT(4);
    static constexpr UINT32 kTtbcr2TbiMask = 0x00000060u;
    static constexpr UINT32 kTtbcr2SepUpstream = 7u << 15u;
    static constexpr UINT32 kTtbcr2Asid16Ps36 = 0x00038011u;
    static constexpr UINT32 kTtbcr2Ps48 = 0x00038005u;

    /* CBn_TTBCR / CBn_TCR (+0x30):
     *   [31]    EAE   : 1 = 64-bit LPAE descriptors
     *   [23]    EPD1  : 1 = disable TTBR1 walks
     *   [15:14] TG0   : 0 = 4 KiB granule
     *   [13:12] SH0   : 2 = Outer-Shareable walks
     *   [11:10] ORGN0 : 0 = Outer Non-Cacheable walks
     *   [9:8]   IRGN0 : 0 = Inner Non-Cacheable walks
     *   [5:0]   T0SZ  : 64 - inputBits (32->4GiB/32b, 28->64GiB/36b, 25->512GiB/39b)
     *   0x80802020    = EAE | EPD1 | SH0(outer) | TG0(4K) | T0SZ(32) */
    static constexpr UINT32 kTtbcrBase4kNcWalk = 0x80802000u;
    static constexpr UINT32 kTtbcrT0szMask = 0x0000003Fu;
    static constexpr UINT32 kTtbcrVa32 = 0x80802020u; /* T0SZ=32 -> 32-bit IA (4 GiB) */
    static constexpr UINT32 kTtbcrVa36 = 0x8080201Cu; /* T0SZ=28 -> 36-bit IA (64 GiB) */
    static constexpr UINT32 kTtbcrVa39 = 0x80802019u; /* T0SZ=25 -> 39-bit IA (512 GiB) */

    /* CBn_MAIR0 (+0x38) / CBn_MAIR1 (+0x3C) (little-endian byte order):
     *   Attr0 [7:0]   = 0x44 : Normal, Inner/Outer Non-Cacheable
     *   Attr1 [15:8]  = 0xFF : Normal, Inner/Outer Write-Back RW-Allocate
     *   Attr2 [23:16] = 0x00 : Device-nGnRnE
     *   Attr3 [31:24] = 0x00 : Device-nGnRnE */
    static constexpr UINT32 kMair0Default = 0x0000FF44u;
    static constexpr UINT32 kMair1Default = 0x00000000u;
    static constexpr UINT8 kMairAttrNormalNc = 0x44u;
    static constexpr UINT8 kMairAttrNormalWbWa = 0xFFu;
    static constexpr UINT8 kMairAttrDeviceNgNrNe = 0x00u;

    /* CBn_SCTLR (+0x00):
     *   [0]  M       (0x0001): Stage-1 MMU enable
     *   [1]  TRE     (0x0002): TEX remap enable
     *   [2]  AFE     (0x0004): Access Flag enable
     *   [5]  CFRE    (0x0020): Context fault report enable
     *   [6]  CFIE    (0x0040): Context fault interrupt enable
     *   [7]  CFCFG=0         : Terminate on fault (no stall)
     *   [8]  HUPCF   (0x0100): Hit under previous context fault
     *   [12] ASIDPNE (0x1000): ASID private (SM8250 MMU-500 may read back 0, int-009) */
    static constexpr UINT32 kSctlrM = BIT(0);
    static constexpr UINT32 kSctlrStage1Enable = 0x00001167u;
    static constexpr UINT32 kSctlrStage1Passthrough = 0x00001166u;
    static constexpr UINT32 kSctlrCheckMask = 0x00000167u;
    static constexpr UINT32 kSctlrAsidPne = BIT(12);

    /* CBn_ACTLR (+0x04) & CBn_FSR (+0x58). */
    static constexpr UINT32 kActlrCpre = BIT(1);         /* MMU-500 errata 841119/826419 */
    static constexpr UINT32 kFsrFaultMask = 0xC00001FEu; /* MULTI|SS|UUT|ASF|TLBLKF|TLBMCF|EF|PF|AFF|TF */

    static inline constexpr UINT32 MakeTtbcr4k(UINT32 inputBits)
    {
        return kTtbcrBase4kNcWalk | ((64u - inputBits) & kTtbcrT0szMask);
    }

    static inline constexpr UINT32 MakeTtbcr2(UINT32 pasizeCode, BOOL asid16 = TRUE,
                                              UINT32 sep = 7u)
    {
        return (pasizeCode & 0x7u) | (asid16 ? kTtbcr2Asid16 : 0u) | ((sep & 0x7u) << 15u);
    }

    static inline constexpr UINT64 MakeTtbr0(UINT16 asid, UINT64 rootPa)
    {
        return ((UINT64)asid << 48u) | (rootPa & kPaMask);
    }
};

/* ============================================================================================
 * 4. Read-Budgeted Physical Page-Table Graph Auditor (I-1)
 * ============================================================================================ */

struct IoSmmuPhysRange {
    UINT64 base = 0;
    UINT64 bytes = 0;
};

/* Callback to read one 4 KiB physical page-table page (512 x UINT64) at `pa`.
 * Returns TRUE on success, FALSE on I/O or unmapped-PA error. */
typedef BOOL (*IoSmmuReadPageFn)(VOID *ctx, UINT64 pa, UINT64 *outEntries512);

/* Optional caller-supplied scratch buffer so kernel callers keep stack usage < 400 bytes. */
struct IoSmmuAuditScratch {
    static constexpr UINT32 kInlineVisitedCap = 1280u;
    UINT64 l1[kEntriesPerTable]{};
    UINT64 l2[kEntriesPerTable]{};
    UINT64 l3[kEntriesPerTable]{};
    UINT64 *visitedPas = nullptr; /* optional external visited array; nullptr -> inlineVisited */
    UINT32 visitedCap = 0;
    UINT64 inlineVisited[kInlineVisitedCap]{};
};

struct IoSmmuAuditConfig {
    UINT64 rootPa = 0;
    UINT32 inputBits = 39u;         /* 32..39 for 3-level 4K stage-1 */
    UINT32 outputBits = 36u;        /* 32, 36, 40, 42, 44, 48 */
    const IoSmmuPhysRange *poolRanges = nullptr;
    UINT32 poolRangeCount = 0;
    UINT32 maxTableReads = 2048u;   /* strict read budget (counts 4 KiB table page reads) */
    BOOL allowBlocks2M = TRUE;      /* allow valid L2 2 MiB block leaves (0b01) */
    BOOL allowBlocks1G = FALSE;     /* reject L1 1 GiB block leaves by default */
    UINT64 skipL1Mask = 0;          /* optional bitmask of L1[0..63] foreign shared subtrees to skip */
    IoSmmuAuditScratch *scratch = nullptr; /* optional scratch to avoid stack buffers in kernel */
};

struct IoSmmuAuditReport {
    IoSmmuStatus status = IoSmmuStatus::Ok;
    UINT32 tablesRead = 0;          /* total 4 KiB table pages read (root + L2 + L3) */
    UINT32 l2Tables = 0;            /* L2 tables walked */
    UINT32 l3Tables = 0;            /* L3 tables walked */
    UINT64 pages4K = 0;             /* valid L3 4 KiB page leaves */
    UINT64 blocks2M = 0;            /* valid L2 2 MiB block leaves */
    UINT64 blocks1G = 0;            /* valid L1 1 GiB block leaves (when allowBlocks1G=TRUE) */
    UINT64 offendingVa = 0;         /* IOVA of offending descriptor on failure */
    UINT64 offendingDesc = 0;       /* offending descriptor value (or rootPa) on failure */
    UINT32 offendingLevel = 0;      /* 1, 2, or 3 on failure (0 for config/root check) */
};

/* Walk the live physical L1 -> L2 -> L3 descriptor graph with a strict read budget.
 * Returns outReport->status (IoSmmuStatus::Ok when every invariant holds). */
IoSmmuStatus IoSmmuAudit(const IoSmmuAuditConfig &cfg, IoSmmuReadPageFn readPage, VOID *ctx,
                         IoSmmuAuditReport *outReport);

/* ============================================================================================
 * 5. Reusable 4K 3-Level Stage-1 Page-Table Engine (IoSmmuPgtable)
 * ============================================================================================ */

struct IoSmmuTablePage {
    UINT64 *virt = nullptr;
    UINT64 pa = 0;
};

struct IoSmmuSlot {
    IoSmmuTablePage page{};
    UINT32 key = 0;
    UINT16 validCount = 0;
    UINT16 reserved = 0;
};

struct IoSmmuPageOps {
    VOID *ctx = nullptr;
    /* Allocate a zeroed, 4 KiB-aligned page table page. Returns CPU VA or nullptr on OOM. */
    UINT64 *(*allocPage)(VOID *ctx, UINT64 *outPa) = nullptr;
    /* Release a page previously returned by allocPage. May be nullptr if caller owns pool
     * bulk-free; note Pass-1 rollback requires freePage to avoid poisoning on mid-map OOM. */
    VOID (*freePage)(VOID *ctx, UINT64 *va, UINT64 pa) = nullptr;
    /* Optional: clean CPU D-cache to PoC for [va, va + bytes). nullptr for uncached views. */
    VOID (*cleanDcache)(VOID *ctx, VOID *va, BYTES bytes) = nullptr;
    /* Optional: write-ordering barrier before parent link / TLBI. nullptr uses default. */
    VOID (*barrier)(VOID *ctx) = nullptr;
    /* Optional: metadata allocator for dynamic slot growth and O(1) L3 LUT.
     * When nullptr, IoSmmuPgtable uses caller-provided SetSlotStorage() or inline slots. */
    VOID *(*allocMeta)(VOID *ctx, BYTES bytes) = nullptr;
    VOID (*freeMeta)(VOID *ctx, VOID *ptr, BYTES bytes) = nullptr;
};

class IoSmmuPgtable {
public:
    static constexpr UINT32 kDefaultL2Slots = 8u;
    static constexpr UINT32 kDefaultL3Slots = 1056u;
    static constexpr UINT32 kFastL1Count = 4u;    /* O(1) L3 LUT for L1[0..3] (0..4 GiB) */
    static constexpr UINT32 kRetiredMax = 32u;    /* deferred post-TLBI L3 reclaim queue */
    static constexpr UINT32 kMaxPoolRanges = 8u;  /* protected physical pool ranges */
    static constexpr UINT32 kInlineL2Cap = 4u;    /* zero-heap fallback L2 slots */
    static constexpr UINT32 kInlineL3Cap = 16u;   /* zero-heap fallback L3 slots */

    IoSmmuPgtable() = default;
    ~IoSmmuPgtable() { Free(); }
    IoSmmuPgtable(const IoSmmuPgtable &) = delete;
    IoSmmuPgtable &operator=(const IoSmmuPgtable &) = delete;

    /* ---- Lifecycle & Configuration ---- */
    IoSmmuStatus Configure(const IoSmmuPageOps &ops, UINT32 inputBits = 39u,
                           UINT32 outputBits = 48u, UINT32 maxL2Slots = kDefaultL2Slots,
                           UINT32 maxL3Slots = kDefaultL3Slots);

    /* Supply caller-owned static/external slot arrays (zero heap allocation).
     * Must be called before Alloc() when ops.allocMeta is nullptr. */
    IoSmmuStatus SetSlotStorage(IoSmmuSlot *l2Slots, UINT32 l2Cap,
                                IoSmmuSlot *l3Slots, UINT32 l3Cap);

    /* Table-pool physical range protection (I-1): refuse any Map/MapScatter whose target PA
     * overlaps [paBase, paBase + bytes). */
    IoSmmuStatus SetPoolRange(UINT64 paBase, UINT64 bytes);
    IoSmmuStatus AddPoolRange(UINT64 paBase, UINT64 bytes);
    VOID ClearPoolRanges();

    /* Allocate the root L1 table (idempotent once allocated). */
    IoSmmuStatus Alloc();

    /* Release all tables, retired queue, and owned metadata; clears poisoned_ and transient
     * flags while preserving ops, bounds, pool ranges, and policy switches (largePages_,
     * reclaimL3_) so the object can be re-Alloc()'d. */
    VOID Free();

    /* Explicit recovery from Poisoned state (releases all tables and clears poisoned_). */
    VOID Reset() { Free(); }

    /* ---- Core Mapping Operations ---- */
    IoSmmuStatus Map(UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leafBits,
                     BOOL *overwroteValid = nullptr);

    IoSmmuStatus MapScatter(UINT64 iova, const UINT64 *pagePas, UINT32 pageCount,
                            UINT64 leafBits, BOOL *overwroteValid = nullptr);

    IoSmmuStatus Unmap(UINT64 iova, BYTES bytes);

    /* ---- Failure Poisoning (I-1) ---- */
    BOOL IsPoisoned() const { return poisoned_; }
    VOID Poison() { poisoned_ = TRUE; }

    /* ---- GPU Extension Hook 1: Shared L1 Subtree (GAP-22 Phase 2) ---- */
    IoSmmuStatus EnsureL2(UINT32 l1Index, UINT64 *outL1Desc);
    IoSmmuStatus BindSharedL1(UINT32 l1Index, UINT64 l1Desc);
    BOOL HasSharedL1(UINT32 l1Index) const
    {
        if (l1Index >= kEntriesPerTable) return FALSE;
        return (sharedL1Bitmap_[l1Index >> 6u] & (1ull << (l1Index & 63u))) != 0ull ? TRUE : FALSE;
    }
    UINT64 SharedL1MaskLow64() const { return sharedL1Bitmap_[0]; }

    /* ---- GPU Extension Hook 2: 2 MiB Block Fast Path (v116) ---- */
    VOID SetLargePages(BOOL on) { largePages_ = on ? TRUE : FALSE; }
    BOOL LargePages() const { return largePages_; }
    BOOL TakeBlockUnmapFlag()
    {
        return __atomic_exchange_n(&blockUnmapped_, FALSE, __ATOMIC_ACQ_REL);
    }
    UINT64 LargeMapCount() const { return __atomic_load_n(&largeMaps_, __ATOMIC_RELAXED); }

    /* ---- GPU Extension Hook 3: Deferred Empty-L3 Reclamation (v116) ---- */
    VOID SetReclaimEmptyL3(BOOL on) { reclaimL3_ = on ? TRUE : FALSE; }
    BOOL ReclaimEmptyL3() const { return reclaimL3_; }
    /* Free unlinked empty L3 tables AFTER caller completes TLBI + TLBSYNC. */
    UINT32 DrainRetiredL3();
    UINT32 RetiredL3Pending() const { return retiredCount_; }
    UINT64 ReclaimedL3Count() const
    {
        return __atomic_load_n(&l3Reclaimed_, __ATOMIC_RELAXED);
    }

    /* ---- Diagnostics & Self-Audit ---- */
    IoSmmuStatus Describe(UINT64 iova, UINT64 *outL1, UINT64 *outL2, UINT64 *outL3) const;
    IoSmmuStatus DumpL3Range(UINT64 iova, UINT32 startIndex, UINT32 count, UINT64 *out) const;
    UINT64 ReadL2Entry(UINT64 iova) const;

    /* Run read-budgeted physical graph audit over this table's own CPU views.
     * Allocates IoSmmuAuditScratch via ops_.allocMeta when `scratch == nullptr` and allocMeta
     * is available, keeping kernel stack usage minimal. */
    IoSmmuStatus Audit(IoSmmuAuditReport *outReport, UINT32 maxTableReads = 2048u,
                       IoSmmuAuditScratch *scratch = nullptr) const;

    /* ---- Accessors ---- */
    BOOL IsAllocated() const { return root_.virt != nullptr ? TRUE : FALSE; }
    UINT64 RootPa() const { return root_.pa; }
    UINT64 *Root() const { return root_.virt; }
    UINT32 L2Count() const { return l2Count_; }
    UINT32 L3Count() const { return l3Count_; }
    UINT32 InputBits() const { return inputBits_; }
    UINT32 OutputBits() const { return outputBits_; }

    /* Default ordering barrier (dsb ishst on arm64 kernel, seq_cst fence on host). */
    static VOID DefaultBarrier();

private:
    static constexpr UINT32 kSlotStart = 8u;
    static constexpr UINT16 kLutEmpty = 0xFFFFu;

    IoSmmuStatus AllocTablePage(IoSmmuTablePage *out);
    VOID FreeTablePage(const IoSmmuTablePage &page);
    VOID CleanDcache(VOID *va, BYTES bytes) const;
    VOID Barrier() const;
    IoSmmuStatus GrowSlots(IoSmmuSlot **slots, UINT32 *cap, UINT32 used, UINT32 limit,
                           BOOL *ownsSlots, IoSmmuSlot *inlineBuf, UINT32 inlineCap);
    IoSmmuSlot *FindL2(UINT32 l1Index) const;
    IoSmmuSlot *GetL2(UINT32 l1Index, IoSmmuStatus *outErr);
    IoSmmuSlot *FindL3(UINT32 key) const;
    VOID RegisterL3(UINT32 key, UINT32 index);
    VOID UnregisterL3(UINT32 key);
    IoSmmuSlot *SplitBlock(UINT32 key, IoSmmuStatus *outErr);
    IoSmmuSlot *GetL3(UINT32 key, IoSmmuStatus *outErr);
    BOOL ReclaimL3(UINT32 key, IoSmmuSlot *slot);
    UINT32 DrainRetiredInternal();
    BOOL OverlapsProtectedPool(UINT64 pa, UINT64 bytes) const;
    BOOL CheckSharedRange(UINT64 iova, UINT64 bytes) const;
    BOOL RollbackPass1(UINT32 savedL2Count, UINT32 savedL3Count);
    static BOOL SelfReadPageThunk(VOID *ctx, UINT64 pa, UINT64 *outEntries512);

    IoSmmuPageOps ops_{};
    UINT32 inputBits_ = 39u;
    UINT32 outputBits_ = 48u;
    UINT32 l2Max_ = kDefaultL2Slots;
    UINT32 l3Max_ = kDefaultL3Slots;

    IoSmmuTablePage root_{};
    IoSmmuSlot *l2_ = nullptr;
    UINT32 l2Cap_ = 0;
    UINT32 l2Count_ = 0;
    BOOL ownsL2_ = FALSE;

    IoSmmuSlot *l3_ = nullptr;
    UINT32 l3Cap_ = 0;
    UINT32 l3Count_ = 0;
    BOOL ownsL3_ = FALSE;

    /* Optional external slot buffers supplied by SetSlotStorage(). */
    IoSmmuSlot *extL2_ = nullptr;
    UINT32 extL2Cap_ = 0;
    IoSmmuSlot *extL3_ = nullptr;
    UINT32 extL3Cap_ = 0;

    /* Zero-heap inline fallback buffers used only when allocMeta==nullptr and ext==nullptr. */
    IoSmmuSlot inlineL2_[kInlineL2Cap]{};
    IoSmmuSlot inlineL3_[kInlineL3Cap]{};

    /* O(1) L3 lookup tables for L1[0..3] (allocated lazily via ops_.allocMeta when present). */
    UINT16 *l3Lut_[kFastL1Count]{};

    /* 512-bit bitmap of shared read-only L1 slots (no UB for any l1Index in 0..511). */
    UINT64 sharedL1Bitmap_[kEntriesPerTable / 64u]{};

    /* Protected table-pool physical ranges (I-1). */
    IoSmmuPhysRange poolRanges_[kMaxPoolRanges]{};
    UINT32 poolRangeCount_ = 0;

    /* Policy switches (preserved across Free()). */
    BOOL largePages_ = FALSE;
    BOOL reclaimL3_ = FALSE;

    /* Transient state (cleared on Free()/Reset()). */
    BOOL poisoned_ = FALSE;
    BOOL blockUnmapped_ = FALSE;
    IoSmmuTablePage retiredL3_[kRetiredMax]{};
    UINT32 retiredCount_ = 0;

    /* Telemetry counters. */
    UINT64 largeMaps_ = 0;
    UINT64 l3Reclaimed_ = 0;
};

} /* namespace dagu_qcom */

#endif /* DAGU_QCOM_IO_SMMU_PGTABLE_H */

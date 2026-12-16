/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/include/UfsRegs.h
 *
 * [Layer A] SM8250 (kona) UFSHCI / GCC register map, UTP transfer-request and
 * command-descriptor geometry, SCSI/UPIU opcodes and transport timeouts.
 *
 * Zero IOKit, zero C++ runtime state: every symbol here is an `inline constexpr`
 * folded at compile time, so any translation unit that includes this header keeps
 * an empty `__mod_init_func` (macho_gate.py contract).
 *
 * Provenance (all values hardware-verified on dagu, Xiaomi Pad 5 Pro 12.4):
 *   - Host window `ufshc@1d84000 size 0x3000`, GCC window `gcc@100000 size 0x1f0000`
 *     from the device tree of this board.
 *   - GCC branch offsets are the SM8250 `halt_reg` (CBCR) values from
 *     drivers/clk/qcom/gcc-sm8250.c, NOT the SM8550 ones the driver started from:
 *     every UFS branch sits 8..24 bytes lower on kona.
 *   - Slot / descriptor / PRDT geometry, UTRD dword layout and the 32-entry request
 *     list layout are the ones the verified transport in package/NativeUfs runs.
 */
#ifndef DAGU_UFSDISK_REGS_H
#define DAGU_UFSDISK_REGS_H

#include "types.h"
#include "UfsDiskAbi.h"

namespace dagu_ufsdisk {

/* ============================================================================================
 * 1. Physical windows (board device tree truth)
 * ============================================================================================ */

inline constexpr UINT64 kGccBase = 0x00100000ULL;   /* gcc@100000, size 0x1f0000  */
inline constexpr UINT64 kUfsHcBase = 0x01D84000ULL; /* ufshc@1d84000, size 0x3000 */
inline constexpr UINT64 kUfsHcSize = 0x00003000ULL;
inline constexpr UINT64 kAppsSmmuBase = 0x15000000ULL; /* apps_smmu, size 0xd0000 (QcomAppsSmmu owns it) */

/* ============================================================================================
 * 2. UFSHCI host controller registers (offsets from kUfsHcBase)
 * ============================================================================================ */

inline constexpr UINT32 kUfsRegCap      = 0x00; /* Controller capabilities            */
inline constexpr UINT32 kUfsRegVer      = 0x08; /* UFSHCI version                     */
inline constexpr UINT32 kUfsRegAhit     = 0x18; /* Auto-hibernate idle timer          */
inline constexpr UINT32 kUfsRegIs       = 0x20; /* Interrupt status                   */
inline constexpr UINT32 kUfsRegIe       = 0x24; /* Interrupt enable                   */
inline constexpr UINT32 kUfsRegHcs      = 0x30; /* Host controller status             */
inline constexpr UINT32 kUfsRegHce      = 0x34; /* Host controller enable             */
inline constexpr UINT32 kUfsRegUecpa    = 0x38; /* UIC error code, PHY adapter layer  */
inline constexpr UINT32 kUfsRegUecda    = 0x3C; /* UIC error code, data link layer    */
inline constexpr UINT32 kUfsRegUecn     = 0x40; /* UIC error code, network layer      */
inline constexpr UINT32 kUfsRegUect     = 0x44; /* UIC error code, transport layer    */
inline constexpr UINT32 kUfsRegUecdme   = 0x48; /* UIC error code, DME layer          */
inline constexpr UINT32 kUfsRegUtrlba   = 0x50; /* UTP transfer request list base, lo */
inline constexpr UINT32 kUfsRegUtrlbau  = 0x54; /* UTP transfer request list base, hi */
inline constexpr UINT32 kUfsRegUtrldbr  = 0x58; /* UTP transfer request doorbell      */
inline constexpr UINT32 kUfsRegUtriacr  = 0x5C; /* UTP transfer request IA control    */
inline constexpr UINT32 kUfsRegUtmrlba  = 0x60; /* UTP task management list base, lo  */
inline constexpr UINT32 kUfsRegUtmrlbau = 0x64; /* UTP task management list base, hi  */
inline constexpr UINT32 kUfsRegUtmrldbr = 0x68; /* UTP task management doorbell       */
inline constexpr UINT32 kUfsRegUiccmd   = 0x90; /* UIC command                        */
inline constexpr UINT32 kUfsRegUcmdarg1 = 0x94; /* UIC command argument 1             */
inline constexpr UINT32 kUfsRegUcmdarg2 = 0x98; /* UIC command argument 2 / result    */
inline constexpr UINT32 kUfsRegUcmdarg3 = 0x9C; /* UIC command argument 3 / value     */

/* ---- CAP (capabilities) ------------------------------------------------------------------ */
inline constexpr UINT32 kUfsCapNutrsMask = 0x0000001FU; /* [4:0] NUTRS: request list entries - 1     */
inline constexpr UINT32 kUfsCap64As      = 0x01000000U; /* [24]  64AS: 64-bit host addressing        */

/* ---- IS / IE (interrupt status / enable) ------------------------------------------------- */
inline constexpr UINT32 kUfsIsUtrcs = 1U << 0;  /* UTP transfer request completion        */
inline constexpr UINT32 kUfsIsUcdcs = 1U << 1;  /* UTP command descriptor (UIC) completion*/
inline constexpr UINT32 kUfsIsUccs  = 1U << 10; /* UIC command completion                 */
inline constexpr UINT32 kUfsIsUecs  = 1U << 11; /* UIC error (PHY adapter / data link)    */
inline constexpr UINT32 kUfsIsUces  = 1U << 12; /* UIC error (network / transport / DME)  */
/* Latched fatal conditions: DFES (bit 16), UTPES (bit 17), HCFES (bit 18) and the two UIC
 * error sources. A command that sees any of these is never retried; the transport is
 * quarantined so no later caller can drive a buffer the controller may still own. */
inline constexpr UINT32 kUfsIsFatalStatus = 0x00071880U;

/* ---- HCS (host controller status) -------------------------------------------------------- */
inline constexpr UINT32 kUfsHcsUtrdy  = 1U << 0;  /* UTP transfer request list ready  */
inline constexpr UINT32 kUfsHcsUtmrdy = 1U << 1;  /* UTP task management list ready   */
inline constexpr UINT32 kUfsHcsUcrdy  = 1U << 3;  /* UIC command ready                */
/* HCS value that proves the firmware/ABL left every queue idle: UTRDY|UTMRRDY|UCRDY|UEDATY. */
inline constexpr UINT32 kUfsHcsReadyMask = 0x0000000FU;

/* ---- HCE (host controller enable) -------------------------------------------------------- */
inline constexpr UINT32 kUfsHceUec = 1U << 0; /* fatal host controller error */

/* ---- UIC commands ------------------------------------------------------------------------ */
inline constexpr UINT32 kUfsUicDmeGet = 0x01U;
inline constexpr UINT32 kUfsUicDmeSet = 0x02U;
inline constexpr UINT32 kUfsUicDmePeerGet = 0x03U;
inline constexpr UINT32 kUfsUicDmePeerSet = 0x04U;

/* ---- GIC SPI used by the controller (level, as Linux ufshcd uses it) --------------------- */
inline constexpr UINT32 kUfsIrqSpi = 265U;
inline constexpr UINT32 kUfsIrqGic = kUfsIrqSpi + 32U; /* 297 on this board */

/* ============================================================================================
 * 3. GCC (global clock controller) UFS branches - SM8250 (kona) offsets
 *
 * GDSCR: same offset on SM8250 and SM8550. Branch enables: every UFS branch sits
 * 8..24 bytes lower on kona than on SM8550, so the SM8550 offsets would touch the
 * wrong register. `gcc_ufs_phy_ahb_clk` and `gcc_aggre_ufs_phy_axi_clk` set
 * hwcg_bit=1 on this SoC too, so CLK_OFF=1 on an idle branch is normal.
 * ============================================================================================ */

inline constexpr UINT64 kGccUfsPhyGdscr            = 0x00077004ULL;
inline constexpr UINT64 kGccUfsMemPhyGdscr         = 0x0009E000ULL; /* SM8550 only; a harmless read here */
inline constexpr UINT64 kGccUfsPhyAxiEnable        = 0x00077010ULL;
inline constexpr UINT64 kGccUfsPhyAhbEnable        = 0x00077018ULL;
inline constexpr UINT64 kGccUfsPhyTxSymbol0Enable  = 0x0007701CULL;
inline constexpr UINT64 kGccUfsPhyRxSymbol0Enable  = 0x00077020ULL;
inline constexpr UINT64 kGccUfsPhyUniproCoreEnable = 0x0007705CULL;
inline constexpr UINT64 kGccUfsPhyIceCoreEnable    = 0x00077064ULL;
inline constexpr UINT64 kGccUfsPhyPhyAuxEnable     = 0x0007709CULL;
inline constexpr UINT64 kGccUfsPhyRxSymbol1Enable  = 0x000770B8ULL;
inline constexpr UINT64 kGccAggreUfsPhyAxiEnable   = 0x000770CCULL; /* gcc_aggre_ufs_phy_axi_clk */

inline constexpr UINT32 kGccBranchEnableBit = 0x1U;
inline constexpr UINT32 kGccGdscrPowerOn    = 0x80000000U; /* GDSCR[31] PWR_ON */
inline constexpr UINT32 kGccCbcrClockOff    = 0x80000000U; /* CBCR[31] CLK_OFF */

/* ============================================================================================
 * 4. UTP transfer-request list and command-slot geometry
 *
 * Up to 32 commands may be in flight, each with its own request-list entry (32 bytes),
 * UTP command descriptor (UCD) and data area. Region A is one contiguous, cached
 * allocation holding slots 0..kUfsRegionSlots-1: slot 0 keeps the original layout (UCD at
 * kUfsUcdOffset, data at kUfsDataOffset), the others follow in kUfsUcdStride steps.
 * Offset 0 of region A holds the request list (UTRLBA) unless the list gets a page of
 * its own; the stream is not cache coherent and two 32-byte entries share one 64-byte
 * line, so with the list in region A, slot `s` uses entry `2s` (cleaning one entry must
 * never write a stale copy over the controller's completion of another).
 * A list page mapped write-combined (uncached, like Linux's coherent DMA on this stream)
 * lets slot `s` use entry `s`, so all 32 entries serve: region B then holds slots
 * kUfsRegionSlots..kUfsSlots-1 with descriptors first and data after.
 * ============================================================================================ */

inline constexpr UINT32 kUfsUcdOffset  = 4096U;    /* UCD of slot 0 (slots < kUfsRegionSlots) */
inline constexpr UINT32 kUfsRspOffset  = 512U;     /* response UPIU inside a UCD              */
inline constexpr UINT32 kUfsPrdtOffset = 1024U;    /* PRDT inside a UCD                       */
inline constexpr UINT32 kUfsDataOffset = 8192U;    /* data area of slot 0                     */
inline constexpr UINT32 kUfsDataMax    = 131072U;  /* 32 x 4 KiB staged per slot              */
inline constexpr UINT32 kUfsSlots      = 32U;      /* command slots when region B exists      */
inline constexpr UINT32 kUfsRegionSlots = 16U;     /* slots inside region A                   */
inline constexpr UINT32 kUfsUcdStride  = 2048U;    /* per-slot UCD spacing inside a region    */
inline constexpr UINT32 kUfsUtrdBytes  = 32U;      /* one request-list entry                  */
inline constexpr UINT32 kUfsRspBytes   = 512U;     /* response UPIU window per UCD            */
inline constexpr UINT32 kUfsPrdBytes   = 16U;      /* one PRD entry: addr lo/hi, 0, len - 1   */

inline constexpr UINT32 kUfsExtraUcdOffset = kUfsDataOffset + kUfsDataMax; /* 139264 */
inline constexpr UINT32 kUfsExtraDataOffset =
    (kUfsExtraUcdOffset + (kUfsRegionSlots - 1U) * kUfsUcdStride + 4095U) & ~4095U; /* 172032 */
inline constexpr UINT32 kUfsDmaBytes           = kUfsExtraDataOffset + (kUfsRegionSlots - 1U) * kUfsDataMax;
inline constexpr UINT32 kUfsDmaBytesOneSlot    = kUfsDataOffset + kUfsDataMax;
inline constexpr UINT32 kUfsDmaBytesEightSlots = kUfsExtraDataOffset + 7U * kUfsDataMax;
inline constexpr UINT32 kUfsRegionBDataOffset  = kUfsRegionSlots * kUfsUcdStride;
inline constexpr UINT32 kUfsRegionBBytes       = kUfsRegionBDataOffset + kUfsRegionSlots * kUfsDataMax;
inline constexpr UINT32 kUfsListPageBytes      = 4096U; /* own request-list page (32 x 32 B + slack) */

/* Region A offset of slot `slot` (< kUfsRegionSlots). */
inline constexpr UINT32 ufsSlotUcdOffset(UINT32 slot)
{
    return slot ? kUfsExtraUcdOffset + (slot - 1U) * kUfsUcdStride : kUfsUcdOffset;
}
inline constexpr UINT32 ufsSlotDataOffset(UINT32 slot)
{
    return slot ? kUfsExtraDataOffset + (slot - 1U) * kUfsDataMax : kUfsDataOffset;
}
/* Request-list entry of slot `slot` when the list lives in region A. */
inline constexpr UINT32 ufsSlotEntry(UINT32 slot) { return 2U * slot; }
inline constexpr UINT32 ufsSlotUtrdOffset(UINT32 slot) { return kUfsUtrdBytes * ufsSlotEntry(slot); }

/* ============================================================================================
 * 5. UTRD (UTP transfer request descriptor) dwords, as the verified transport programs them
 * ============================================================================================ */

inline constexpr UINT32 kUfsUtrdDwords          = 8U;
inline constexpr UINT32 kUfsUtrdDword0Fixed     = 0x10000000U; /* set on every request issued here */
inline constexpr UINT32 kUfsUtrdDword0Irq       = 1U << 24;    /* request completion raises IS.UTRCS */
inline constexpr UINT32 kUfsUtrdDword0DirShift  = 25U;         /* data direction field              */
inline constexpr UINT32 kUfsUtrdDword2OcsInvalid = 0x0000000FU;
inline constexpr UINT32 kUfsUtrdDword4UcdLo     = 4U;
inline constexpr UINT32 kUfsUtrdDword5UcdHi     = 5U;
inline constexpr UINT32 kUfsUtrdDword6Rsp       = 6U; /* (bytes >> 2) | ((offset >> 2) << 16) */
inline constexpr UINT32 kUfsUtrdDword7Prdt      = 7U; /* entries      | ((offset >> 2) << 16) */
inline constexpr UINT32 kUfsUtrdOcsOffset       = 8U; /* byte offset of the OCS byte in a UTRD */

/* UTRD data direction */
inline constexpr UINT32 kUfsDirNone         = 0U;
inline constexpr UINT32 kUfsDirToDevice     = 1U; /* host -> device (WRITE)          */
inline constexpr UINT32 kUfsDirFromDevice   = 2U; /* device -> host (READ)           */

/* ============================================================================================
 * 6. UPIU transaction types and SCSI opcodes
 * ============================================================================================ */

inline constexpr UINT8 kUpiuNopOut        = 0x00U;
inline constexpr UINT8 kUpiuCommand       = 0x01U;
inline constexpr UINT8 kUpiuResponse      = 0x21U;
inline constexpr UINT8 kUpiuNopIn         = 0x20U;
inline constexpr UINT8 kUpiuQueryRequest  = 0x16U;
inline constexpr UINT8 kUpiuQueryResponse = 0x36U;
inline constexpr UINT8 kUpiuTaskMgmtReq   = 0x04U;

/* UPIU flags byte (offset 1 of a command UPIU) */
inline constexpr UINT8 kUpiuFlagDataIn  = 0x40U; /* R: device -> host */
inline constexpr UINT8 kUpiuFlagDataOut = 0x20U; /* W: host -> device */

inline constexpr UINT8 kScsiTestUnitReady    = 0x00U;
inline constexpr UINT8 kScsiStartStopUnit    = 0x1BU;
inline constexpr UINT8 kScsiRead10           = 0x28U;
inline constexpr UINT8 kScsiWrite10          = 0x2AU;
inline constexpr UINT8 kScsiSynchronizeCache10 = 0x35U;
inline constexpr UINT8 kScsiReadCapacity10   = 0x25U;

/* WRITE(10) CDB byte 1: FUA */
inline constexpr UINT8 kScsiWrite10Fua = 0x08U;
/* START STOP UNIT: power condition field, ACTIVE */
inline constexpr UINT8 kScsiStartStopActive = 0x10U;

/* SCSI status bytes worth retrying (device temporarily refuses, queue full) */
inline constexpr UINT32 kScsiStatusBusy        = 0x08U;
inline constexpr UINT32 kScsiStatusTaskSetFull = 0x28U;

/* UFS query functions (Query Request UPIU byte 12) */
inline constexpr UINT8 kUfsQueryReadDescriptor  = 0x03U;
inline constexpr UINT8 kUfsQueryReadFlag        = 0x05U;
/* Well-known logical units */
inline constexpr UINT8 kUfsWellKnownUfsDevice = 0xD0U;

/* ============================================================================================
 * 7. Transfer limits and timeouts
 * ============================================================================================ */

/* Command -> device bytes: zero-copy ceiling per command and per PRD, and the staged ceiling
 * (the slot data area). Keep in step with UfsDiskAbi.h. */
inline constexpr UINT32 kUfsXferMax = UFSDISK_MAX_XFER_BYTES;   /* 1 MiB  */
inline constexpr UINT32 kUfsPrdMax  = 256U * 1024U;             /* 256 KiB per PRD */
inline constexpr UINT32 kUfsMaxPrds = (kUfsUcdStride - kUfsPrdtOffset) / kUfsPrdBytes; /* 64 */
/* Block counts that correspond to those ceilings (4 KiB blocks). */
inline constexpr UINT32 kUfsMaxXferBlocks   = kUfsXferMax / 4096U;  /* 256 */
inline constexpr UINT32 kUfsMaxStagedBlocks = kUfsDataMax / 4096U;  /*  32 */

/* Completion timeouts in microseconds (as verified on hardware). */
inline constexpr UINT32 kUfsTimeoutNop       = 200000U;   /*  200 ms */
inline constexpr UINT32 kUfsTimeoutQuery     = 200000U;   /*  200 ms */
inline constexpr UINT32 kUfsTimeoutScsi      = 200000U;   /*  200 ms (TUR, START STOP) */
inline constexpr UINT32 kUfsTimeoutReadWrite = 5000000U;  /*    5 s */
inline constexpr UINT32 kUfsTimeoutSyncCache = 10000000U; /*   10 s */
inline constexpr UINT32 kUfsTimeoutUic       = 100000U;   /*  100 ms */

/* BUSY / TASK SET FULL retry schedule: 50 attempts, 50/100/200/400 us then 1 ms. */
inline constexpr UINT32 kUfsBusyRetries = 50U;

/* Hybrid completion wait: a waiter polls for this many microseconds, then sleeps on the
 * controller's completion interrupt (boot-arg `ufsdisk-spin-us` overrides). */
inline constexpr UINT32 kUfsDefaultSpinUs = 200U;

/* ============================================================================================
 * 8. Compile-time consistency with the frozen ABI
 * ============================================================================================ */

static_assert(kUfsMaxPrds == UFSDISK_MAX_PRDS, "PRDT capacity must match the ABI's UFSDISK_MAX_PRDS");
static_assert(kUfsDataMax == UFSDISK_SLOT_DATA_MAX_BYTES, "slot data area must match UFSDISK_SLOT_DATA_MAX_BYTES");
static_assert(kUfsXferMax == UFSDISK_MAX_XFER_BYTES, "zero-copy ceiling must match UFSDISK_MAX_XFER_BYTES");
static_assert(kUfsUtrdDwords * 4U == kUfsUtrdBytes, "UTRD dwords must fill one request-list entry");
static_assert(ufsSlotUcdOffset(kUfsRegionSlots - 1U) + kUfsPrdtOffset + kUfsPrdBytes <= kUfsExtraDataOffset,
              "slot descriptors would overlap the data area");
static_assert(ufsSlotUtrdOffset(kUfsRegionSlots - 1U) + kUfsUtrdBytes <= kUfsUcdOffset,
              "the request list in region A would overlap slot 0's descriptor");

} /* namespace dagu_ufsdisk */

#endif /* DAGU_UFSDISK_REGS_H */

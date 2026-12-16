// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2Smmu.h - IRIS2 (venus_ns) stage-1 SMMU adapter over package/_Qcom/smmu.
 *
 * Why this exists: Venus speaks 32-bit addresses in HFI 4xx packets while XNU RAM on this board
 * lives above 4 GiB. Every video DMA buffer is therefore translated from a 32-bit IOVA window
 * [0x25800000, 0xE0000000) to arbitrary 64-bit physical pages.
 *
 * Wave 3 W3-2 architecture:
 *   - Hardware MMIO window ownership (cache-inhibited DaguMmioWindow), lock serialization, SMR/CB
 *     allocation, context-bank programming (SID 0x2100 / mask 0x0400, CB_ACTLR = 0x103), shared
 *     bypass fallback, fault diagnostics, teardown restore, and strictly per-bank localized TLB
 *     invalidation (CB_S1_TLBIASID + CB_S1_TLBIALL + CB_TLBSYNC; never global GR0_TLBIALLNSNH)
 *     are delegated to dagu_qcom::QcomAppsSmmu (package/_Qcom/smmu/QcomAppsSmmu.h).
 *   - ARMv8 4 KiB 3-level LPAE Stage-1 page-table management (descriptor encoding, Map/MapScatter,
 *     Unmap, deferred post-TLBI empty-L3 reclamation) is delegated to dagu_qcom::IoSmmuPgtable
 *     (package/_Qcom/smmu/IoSmmuPgtable.h).
 *   - This class retains the IRIS2-specific 32-bit first-fit IOVA allocator, live mapping table,
 *     and public API contract shared with Iris2Device / host tests.
 *
 * Encodings: freestanding C++17, no STL, no exceptions, no RTTI, zero static constructors.
 */
#ifndef UNIXNU_VIDEO_IRIS2SMMU_H
#define UNIXNU_VIDEO_IRIS2SMMU_H

#include "types.h"
#include "soc/Qcom/smmu/QcomAppsSmmu.h"
#include "soc/Qcom/smmu/IoSmmuPgtable.h"

namespace dagu_video {

class Iris2Smmu {
public:
    static constexpr UINT32 kSidVenusNs = 0x2100u;
    static constexpr UINT32 kSidMask = 0x0400u;
    /* 32-bit IOVA window matching kona-vidc.dtsi:75 venus_ns
     * qcom,iommu-dma-addr-pool = <0x25800000 0xba800000> (outside venus_sec_non_pixel
     * 0x01000000..0x25800000). */
    static constexpr UINT32 kIovaBase = 0x25800000u;
    static constexpr UINT32 kIovaLimit = 0xE0000000u;

    /* Canonical Apps SMMU geometry constants owned by dagu_qcom::QcomAppsSmmu. */
    static constexpr UINT64 kSmmuBase = dagu_qcom::kAppsSmmuBase;
    static constexpr UINT32 kSmmuSize = dagu_qcom::kAppsSmmuSize;

    struct SmmuOps {
        UINT32 (*read32)(void *ctx, UINT64 off);
        void (*write32)(void *ctx, UINT64 off, UINT32 val);
        UINT64 (*read64)(void *ctx, UINT64 off);
        void (*write64)(void *ctx, UINT64 off, UINT64 val);
        void *(*alloc_page)(void *ctx, UINT64 *out_pa); /* zeroed 4 KiB page */
        void (*free_page)(void *ctx, void *va, UINT64 pa);
        void (*cache_clean)(void *ctx, void *va, UINT32 len);
        void *ctx;
    };

    enum Status : INT32 {
        kOk                 = 0,
        kErrArgument        = -1,
        kErrNotInitialised  = -2,
        kErrGeometry        = -3,  /* IDR0/1/2 unusable on this block */
        kErrNoSmr           = -4,
        kErrNoBank          = -5,
        kErrStreamInUse     = -6,  /* an SMR already matches venus_ns */
        kErrIovaExhausted   = -7,
        kErrNoMapping       = -8,
        kErrTableFull       = -9,  /* page-table or mapping-table capacity */
        kErrNoMemory        = -10,
        kErrAbove4G         = -11, /* bypass mode requires pa + size <= 4 GiB */
        kErrUnaligned       = -12,
        kErrTlbSync         = -13
    };

    /* GR0 / GR1 register offset aliases from dagu_qcom::QcomAppsSmmu (for diagnostics & tests). */
    static constexpr UINT64 kRegScr0 = dagu_qcom::kSmmuRegScr0;
    static constexpr UINT64 kRegAcr = dagu_qcom::kSmmuRegAcr;
    static constexpr UINT64 kRegIdr0 = dagu_qcom::kSmmuRegIdr0;
    static constexpr UINT64 kRegIdr1 = dagu_qcom::kSmmuRegIdr1;
    static constexpr UINT64 kRegIdr2 = dagu_qcom::kSmmuRegIdr2;
    static constexpr UINT64 kRegSmrBase = dagu_qcom::kSmmuRegSmrBase;
    static constexpr UINT64 kRegS2crBase = dagu_qcom::kSmmuRegS2crBase;
    static constexpr UINT64 kRegCbarBase = dagu_qcom::kSmmuRegCbarBase;
    static constexpr UINT64 kRegCba2rBase = dagu_qcom::kSmmuRegCba2rBase;

    static constexpr UINT32 kRegGr0Gfsr = dagu_qcom::kSmmuRegGfsr;
    static constexpr UINT32 kRegGr0Gfsynr0 = dagu_qcom::kSmmuRegGfsynr0;
    static constexpr UINT32 kRegGr0Gfsynr1 = dagu_qcom::kSmmuRegGfsynr1;
    static constexpr UINT32 kRegGr0Gfsynr2 = dagu_qcom::kSmmuRegGfsynr2;
    /* Documented offset only (used by host tests to assert 0 global TLBI writes — D1-3). */
    static constexpr UINT32 kRegGr0TlbiAllNsnh = dagu_qcom::kSmmuRegTlbiAllNsnh;
    static constexpr UINT32 kRegGr0TlbGSync = dagu_qcom::kSmmuRegTlbGSync;
    static constexpr UINT32 kRegGr0TlbGStatus = dagu_qcom::kSmmuRegTlbGStatus;

    /* Per-context-bank register offset aliases from dagu_qcom::QcomAppsSmmu. */
    static constexpr UINT64 kCbSctlr = dagu_qcom::kSmmuCbSctlr;
    static constexpr UINT32 kCbActlr = dagu_qcom::kSmmuCbActlr;
    static constexpr UINT64 kCbTtbcr2 = dagu_qcom::kSmmuCbTtbcr2;
    static constexpr UINT64 kCbTtbr0 = dagu_qcom::kSmmuCbTtbr0;
    static constexpr UINT64 kCbTtbcr = dagu_qcom::kSmmuCbTtbcr;
    static constexpr UINT64 kCbMair0 = dagu_qcom::kSmmuCbMair0;
    static constexpr UINT64 kCbMair1 = dagu_qcom::kSmmuCbMair1;
    static constexpr UINT64 kCbFsr = dagu_qcom::kSmmuCbFsr;
    static constexpr UINT32 kCbFar = dagu_qcom::kSmmuCbFar;
    static constexpr UINT32 kCbFsynr0 = dagu_qcom::kSmmuCbFsynr0;
    static constexpr UINT64 kCbS1TlbiAsid = dagu_qcom::kSmmuCbS1TlbiAsid;
    static constexpr UINT64 kCbS1TlbiAll = dagu_qcom::kSmmuCbS1TlbiAll;
    static constexpr UINT64 kCbTlbSync = dagu_qcom::kSmmuCbTlbSync;
    static constexpr UINT64 kCbTlbStatus = dagu_qcom::kSmmuCbTlbStatus;

    /* IDR fields. */
    static constexpr UINT32 kIdr0S1Ts = dagu_qcom::kSmmuIdr0S1Ts;
    static constexpr UINT32 kIdr0Exids = dagu_qcom::kSmmuIdr0Exids;
    static constexpr UINT32 kIdr0NumSmrMask = dagu_qcom::kSmmuIdr0NumSmrMask;
    static constexpr UINT32 kIdr1NumCbMask = dagu_qcom::kSmmuIdr1NumCbMask;
    static constexpr UINT32 kIdr1NumPagesShift = dagu_qcom::kSmmuIdr1NumPageNdxbShift;
    static constexpr UINT32 kIdr1NumPagesMask = dagu_qcom::kSmmuIdr1NumPageNdxbMask;
    static constexpr UINT32 kIdr2Ptfs4K = dagu_qcom::kSmmuIdr2Ptfs4K;

    /* SMR / S2CR fields. */
    static constexpr UINT32 kSmrValid = dagu_qcom::kSmmuSmrValid;
    static constexpr UINT32 kSmrMaskShift = dagu_qcom::kSmmuSmrMaskShift;
    static constexpr UINT32 kSmrSidMask = dagu_qcom::kSmmuSmrSidMask;
    static constexpr UINT32 kS2crCbndxMask = dagu_qcom::kSmmuS2crCbndxMask;
    static constexpr UINT32 kS2crShcfgNsh = dagu_qcom::kSmmuS2crShcfgNsh;
    static constexpr UINT32 kS2crShcfgShift = dagu_qcom::kSmmuS2crShcfgShift;
    static constexpr UINT32 kS2crTypeShift = dagu_qcom::kSmmuS2crTypeShift;
    static constexpr UINT32 kS2crTypeMask = dagu_qcom::kSmmuS2crTypeMask;
    static constexpr UINT32 kS2crTypeTranslate = dagu_qcom::kSmmuS2crTypeTranslate;
    static constexpr UINT32 kS2crTypeFault = dagu_qcom::kSmmuS2crTypeFault;

    /* Canonical SM8250 CB profile aliases from dagu_qcom::IoSmmuCbFormat. */
    static constexpr UINT32 kCbarBypass = dagu_qcom::IoSmmuCbFormat::kCbarBypass;
    static constexpr UINT32 kCbarTranslate = dagu_qcom::IoSmmuCbFormat::kCbarStage1Bypass;
    static constexpr UINT32 kCba2rVa64 = dagu_qcom::IoSmmuCbFormat::kCba2rVa64;
    static constexpr UINT32 kTtbcr2Value = dagu_qcom::IoSmmuCbFormat::kTtbcr2Asid16Ps36;
    static constexpr UINT32 kTtbcrT0sz32 = dagu_qcom::IoSmmuCbFormat::kTtbcrVa32;
    static constexpr UINT32 kMair0Value = dagu_qcom::IoSmmuCbFormat::kMair0Default;
    static constexpr UINT32 kSctlrTranslate = dagu_qcom::IoSmmuCbFormat::kSctlrStage1Enable;
    static constexpr UINT32 kSctlrBypass = 0x00000000u; /* shared bypass bank SCTLR.M=0 */
    static constexpr UINT32 kSctlrM = dagu_qcom::IoSmmuCbFormat::kSctlrM;
    /* CB_ACTLR = 0x103 (kona fdt qcom,actlr for Venus 0x2000/0x3ff & 0x2400/0x3ff). */
    static constexpr UINT32 kActlrVenus = dagu_qcom::kSmmuCbActlrQcomDefault;

    /* SMMUv2 fault diagnostics snapshot. Field names are a shared contract with Iris2Device:
     * do not rename. */
    struct FaultDiag {
        UINT32 cb_fsr;
        UINT64 cb_far;
        UINT32 cb_fsynr0;
        UINT32 cb_sctlr;
        UINT32 cb_actlr;
        UINT32 gr0_gfsr;
        UINT32 gr0_gfsynr0;
        UINT32 gr0_gfsynr1;
        UINT32 gr0_gfsynr2;
        UINT32 smr_val;
        UINT32 s2cr_val;
    };

    /* CBAR ownership decode aliases. */
    static constexpr UINT32 kCbarVmidMask = dagu_qcom::kSmmuCbarVmidMask;
    static constexpr UINT32 kCbarTypeShift = dagu_qcom::kSmmuCbarTypeShift;
    static constexpr UINT32 kCbarTypeMask = dagu_qcom::kSmmuCbarTypeMask;

    /* ARMv8 Stage-1 4 KiB LPAE descriptor aliases from dagu_qcom::IoSmmuPgtable.
     * kLeafUnpriv = 0xE43 (AP[1] unprivileged RW required by Venus DMA engine; v131). */
    static constexpr UINT64 kDescTable = dagu_qcom::kDescTypeTable;
    static constexpr UINT64 kLeafUnpriv = dagu_qcom::kLeafGpuUnpriv;
    static constexpr UINT64 kLeafApUnpriv = dagu_qcom::kLeafApRwUnpriv;
    static constexpr UINT64 kPageMask = dagu_qcom::kPaMask;

    /* Capacity. kMaxL3 * 2 MiB = 2 GiB concurrent coverable IOVA (reclaimed on Unmap() via
     * IoSmmuPgtable::SetReclaimEmptyL3(TRUE) + DrainRetiredL3() after localized TLBI).
     * Backing slot arrays live inline inside this object (zero heap, zero static ctors). */
    static constexpr UINT32 kMaxL2 = 4u;
    static constexpr UINT32 kMaxL3 = 1024u;
    static constexpr UINT32 kMaxMappings = 512u;
    static constexpr UINT32 kMaxJournal = 40u;
    static constexpr UINT32 kTlbPollTries = 1000u;

    bool Init(bool bypass_mode, const SmmuOps *ops = nullptr);
    int Map(UINT64 pa, UINT32 size, UINT32 *out_iova);
    /* Map `page_count` arbitrary 4 KiB-aligned physical pages into one contiguous IOVA slice.
     * Not supported in bypass mode (returns kErrArgument if bypass_ is true).
     *
     * Errors: kErrNotInitialised, kErrArgument (null list, zero count, null out pointer, zero PA,
     * or bypass mode), kErrUnaligned (page_pas[i] & 0xFFF != 0), kErrIovaExhausted, kErrTableFull.
     * On any failure no partial mapping is left behind. */
    int MapScatter(const UINT64 *page_pas, UINT32 page_count, UINT32 *out_iova);
    int Unmap(UINT32 iova, UINT32 size);
    void Teardown();

    int ContextBankIndex() const { return bank_; }
    int SmrIndex() const { return smr_; }
    UINT16 Asid() const { return translate_handle_.active ? translate_handle_.asid : 0u; }
    bool IsBypass() const { return bypass_; }

    /* Diagnostics. */
    bool IsReady() const { return ready_; }
    UINT32 NumSmr() const { return num_smr_; }
    UINT32 NumCb() const { return num_cb_; }
    UINT32 CbBaseOffset() const { return cb_base_off_; }
    UINT64 RootPa() const { return (!bypass_ && pt_.IsAllocated()) ? pt_.RootPa() : 0ull; }
    UINT32 LiveMappings() const { return map_count_; }
    UINT32 L3Tables() const { return pt_.L3Count(); }
    UINT32 L2Tables() const { return pt_.L2Count(); }
    bool JournalOverflowed() const { return false; }
    bool TeardownComplete() const { return true; }
    bool TlbSyncLost() const { return tlb_lost_; }
    /* Why the last Init() returned false (kOk when it succeeded). */
    int LastInitError() const { return init_error_; }
    /* Snapshot of fault registers via QcomAppsSmmu (read-only). False when uninitialised. */
    BOOL ReadFaultDiag(FaultDiag *out);

private:
    struct Mapping {
        UINT32 iova;
        UINT64 pa;      /* page_pas[0] for a scatter mapping */
        UINT32 pages;
        bool used;
        bool scatter;   /* MapScatter(): the pages are not contiguous from pa */
    };

    bool Valid() const;
    void InvalidateTlb();
    int AllocIova(UINT32 bytes, UINT32 align, UINT32 *out_iova);
    Mapping *FindMapping(UINT32 iova, UINT32 pages);
    bool AddMapping(UINT32 iova, UINT64 pa, UINT32 pages, bool scatter = false);

    /* IoSmmuPageOps adapters delegating page allocation and PoC cache clean to ops_. */
    static UINT64 *PgAllocPage(VOID *ctx, UINT64 *out_pa);
    static VOID PgFreePage(VOID *ctx, UINT64 *va, UINT64 pa);
    static VOID PgCleanDcache(VOID *ctx, VOID *va, BYTES bytes);

    const SmmuOps *ops_ = nullptr;
    bool ready_ = false;
    bool bypass_ = false;
    bool host_io_bound_ = false;
    UINT32 num_smr_ = 0;
    UINT32 num_cb_ = 0;
    UINT32 cb_base_off_ = 0;
    UINT32 cursor_ = kIovaBase;
    INT32 bank_ = -1;
    INT32 smr_ = -1;

    dagu_qcom::QcomSmmuTranslateHandle translate_handle_{};
    dagu_qcom::QcomSmmuBypassHandle bypass_handle_{};

    dagu_qcom::IoSmmuPgtable pt_{};
    dagu_qcom::IoSmmuSlot l2_slots_[kMaxL2]{};
    dagu_qcom::IoSmmuSlot l3_slots_[kMaxL3]{};

    Mapping maps_[kMaxMappings]{};
    UINT32 map_count_ = 0;

    bool tlb_lost_ = false;
    INT32 init_error_ = 0;
};

}  // namespace dagu_video

#endif  // UNIXNU_VIDEO_IRIS2SMMU_H

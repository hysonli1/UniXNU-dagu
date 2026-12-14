// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2Smmu.h - apps_smmu@15000000 stream/context-bank takeover for the IRIS2 video stream.
 *
 * Why this exists at all: Venus speaks *physical* addresses in HFI 4xx packets, whose address
 * fields are 32-bit. XNU's RAM on this board lives above 4 GiB, so every video buffer has to be
 * translated: the firmware/DMA sees a 32-bit IOVA, the SMMU maps it to any 64-bit PA.
 *
 * Facts (all verified against the read-only sources, not guessed):
 *   apps_smmu@15000000 + 0x100000, GR1 at +0x1000, `qcom,skip-init` (.cache fdt / kona.dtsi)
 *   venus_ns SID 0x2100, mask 0x0400 (kona-vidc.dtsi:78 `iommus = <&apps_smmu 0x2100 0x0400>`)
 *   SMR  0x800 + 4*slot : VALID bit31, MASK [30:16], SID [15:0]
 *   S2CR 0xC00 + 4*slot : CBNDX [7:0], SHCFG [9:8], TYPE [17:16]
 *   CB array base       : (1 << (IDR1.NUMPAGENDXB + 1)) * 4096, then + 0x1000 per bank
 *   CBAR 0x1000+4*bank, CBFRSYNRA 0x1400+4*bank, CBA2R 0x1800+4*bank
 *   CBn  +0x00 SCTLR  +0x10 TTBCR2  +0x20 TTBR0  +0x30 TTBCR  +0x38 MAIR0  +0x3C MAIR1
 *         +0x58 FSR    +0x618 S1_TLBIALL  +0x7F0 TLBSYNC  +0x7F4 TLBSTATUS
 *   (driver/iommu/arm-smmu-regs.h; the same map is already used on this board by
 *    package/NativeUfs-dagu/SmmuTakeover.h and package/Wifi/DaguWifiPhaseB.h)
 *
 * Ownership rules, learned the hard way on this board (package/Wifi/DaguWifiPhaseB.h:640-700):
 *  - The *top* context bank (NUMCB-1) is the shared bypass bank the storage path holds. Never
 *    take it, whatever its registers read.
 *  - A bank is ours only when nobody routes to it, SCTLR.M == 0, TTBR0[47:12] == 0,
 *    CBAR.VMID == 0 and CBAR.TYPE <= 1. "The registers look untouched" is *not* the test: an
 *    untouched bank on this block reads CBAR=0x00010000 and SCTLR=0xE0.
 *  - SMR/S2CR: the stream is exposed only after its context is fully programmed, so S2CR is
 *    written first and SMR (which carries VALID) last.
 *  - S2CR.TYPE is always TRANSLATE (0): BYPASS (1) reads back as FAULT (2) on this family, and
 *    an unmapped stream then aborts the bus. "Bypass" here means a translating context bank
 *    whose SCTLR.M is 0, never S2CR.TYPE=BYPASS.
 *  - Never touch a secure bank: 0x2104 / 0x2101 / 0x2103 belong to the TZ-owned VMIDs and a
 *    write there produces an unrecoverable fault (ARCHITECTURE.md section 2.6).
 *
 * Encodings: freestanding C++17, <stdint.h> only, no STL, no static constructors.
 */
#ifndef UNIXNU_VIDEO_IRIS2SMMU_H
#define UNIXNU_VIDEO_IRIS2SMMU_H

#include "types.h"

namespace dagu_video {

class Iris2Smmu {
public:
    static constexpr UINT32 kSidVenusNs = 0x2100u;
    static constexpr UINT32 kSidMask = 0x0400u;
    /* 32-bit IOVA window: solves "XNU RAM >= 4 GiB does not fit an HFI 4xx u32 address". */
    /* 32-bit IOVA window matching kona-vidc.dtsi:75 venus_ns
     * qcom,iommu-dma-addr-pool = <0x25800000 0xba800000> (outside venus_sec_non_pixel
     * 0x01000000..0x25800000). */
    static constexpr UINT32 kIovaBase = 0x25800000u;
    static constexpr UINT32 kIovaLimit = 0xE0000000u;

    static constexpr UINT64 kSmmuBase = 0x15000000ULL;
    static constexpr UINT32 kSmmuSize = 0x00100000u;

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

    /* GR0 (relative to kSmmuBase; GR1 view is +0x1000 for the array bases). */
    static constexpr UINT64 kRegScr0 = 0x0000u;
    static constexpr UINT64 kRegAcr = 0x0010u;
    static constexpr UINT64 kRegIdr0 = 0x0020u;
    static constexpr UINT64 kRegIdr1 = 0x0024u;
    static constexpr UINT64 kRegIdr2 = 0x0028u;
    static constexpr UINT64 kRegSmrBase = 0x0800u;
    static constexpr UINT64 kRegS2crBase = 0x0C00u;
    static constexpr UINT64 kRegCbarBase = 0x1000u;
    static constexpr UINT64 kRegCba2rBase = 0x1800u;

    /* GR0 global fault-status / fault-syndrome / global-TLBI registers. The global invalidate is
     * what clears the QSMMU-v500 *walk cache*, which a per-bank S1_TLBIALL does not touch
     * (arm-smmu-regs.h: ARM_SMMU_GR0_GFSR / GFSYNRn / TLBIALLNSNH / sTLBGSYNC / sTLBGSTATUS). */
    static constexpr UINT32 kRegGr0Gfsr = 0x0048u;
    static constexpr UINT32 kRegGr0Gfsynr0 = 0x0050u;
    static constexpr UINT32 kRegGr0Gfsynr1 = 0x0054u;
    static constexpr UINT32 kRegGr0Gfsynr2 = 0x0058u;
    static constexpr UINT32 kRegGr0TlbiAllNsnh = 0x0068u;
    static constexpr UINT32 kRegGr0TlbGSync = 0x0070u;
    static constexpr UINT32 kRegGr0TlbGStatus = 0x0074u;

    /* Context-bank register offsets (relative to the bank base). */
    static constexpr UINT64 kCbSctlr = 0x0000u;
    static constexpr UINT32 kCbActlr = 0x0004u;
    static constexpr UINT64 kCbTtbcr2 = 0x0010u;
    static constexpr UINT64 kCbTtbr0 = 0x0020u;
    static constexpr UINT64 kCbTtbcr = 0x0030u;
    static constexpr UINT64 kCbMair0 = 0x0038u;
    static constexpr UINT64 kCbMair1 = 0x003Cu;
    static constexpr UINT64 kCbFsr = 0x0058u;
    static constexpr UINT32 kCbFar = 0x0060u;
    static constexpr UINT32 kCbFsynr0 = 0x0068u;
    static constexpr UINT64 kCbS1TlbiAll = 0x0618u;
    static constexpr UINT64 kCbTlbSync = 0x07F0u;
    static constexpr UINT64 kCbTlbStatus = 0x07F4u;

    /* IDR fields. */
    static constexpr UINT32 kIdr0S1Ts = (1u << 30);
    static constexpr UINT32 kIdr0Exids = (1u << 8);
    static constexpr UINT32 kIdr0NumSmrMask = 0xFFu;
    static constexpr UINT32 kIdr1NumCbMask = 0xFFu;
    static constexpr UINT32 kIdr1NumPagesShift = 28u;
    static constexpr UINT32 kIdr1NumPagesMask = 0x7u;
    static constexpr UINT32 kIdr2Ptfs4K = (1u << 12);

    /* SMR / S2CR fields. */
    static constexpr UINT32 kSmrValid = 0x80000000u;
    static constexpr UINT32 kSmrMaskShift = 16u;
    static constexpr UINT32 kSmrSidMask = 0x7FFFu;
    static constexpr UINT32 kS2crCbndxMask = 0xFFu;
    static constexpr UINT32 kS2crShcfgNsh = 0x3u;
    static constexpr UINT32 kS2crShcfgShift = 8u;
    static constexpr UINT32 kS2crTypeShift = 16u;
    static constexpr UINT32 kS2crTypeMask = 0x3u;
    static constexpr UINT32 kS2crTypeTranslate = 0x0u; /* the only value we ever write */
    static constexpr UINT32 kS2crTypeFault = 0x2u;

    /* CBAR / CB images. The two shapes are the ones already proven on this silicon:
     *  - bypass   : CBAR 0x00010000, SCTLR.M=0, CBA2R.VA64=1 (NativeUfs SmmuTakeover.h:154-166)
     *  - translate: CBAR 0x0001F300 (Type=1, BPSHCFG=NSH, S1_MEMATTR=0xF), TTBCR2 0x00038011,
     *               TTBCR 0x80802020 (TG0=4K, T0SZ=32), MAIR0 0xFF44, SCTLR 0x1167
     *               (A650Smmu.cpp / DaguWifiBoard.h:525-544, bit-for-bit the same image) */
    static constexpr UINT32 kCbarBypass = 0x00010000u;
    static constexpr UINT32 kCbarTranslate = 0x0001F300u;
    static constexpr UINT32 kCba2rVa64 = 0x00000001u;
    static constexpr UINT32 kTtbcr2Value = 0x00038011u;
    static constexpr UINT32 kTtbcrT0sz32 = 0x80802020u;
    static constexpr UINT32 kMair0Value = 0x0000FF44u;
    static constexpr UINT32 kSctlrTranslate = 0x00001167u;
    static constexpr UINT32 kSctlrBypass = 0x00001166u;
    static constexpr UINT32 kSctlrM = 0x1u;
    /* CB_ACTLR image the board's own DT demands for this SMMU block:
     * fdt.dts:11865 `qcom,actlr` on 0x2000/0x3ff and 0x2400/0x3ff = <0x103>, and Linux's
     * arm-smmu.c:6429-6441 writes cb->actlr (= 0x103) into CBn_ACTLR before CBn_SCTLR. */
    static constexpr UINT32 kActlrVenus = 0x00000103u;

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

    /* CBAR ownership decode. */
    static constexpr UINT32 kCbarVmidMask = 0x000000FFu;
    static constexpr UINT32 kCbarTypeShift = 16u;
    static constexpr UINT32 kCbarTypeMask = 0x3u;

    /* ARMv8 stage-1, 4 KiB granule, non-secure: table descriptor 0b11 | PA[47:12];
     * leaf = valid|AP[1]|AF|SH=outer shareable|nG|AttrIndx=0 = 0xE43.
     *
     * AP[1] (bit 6, 0x40) is NOT optional here. 0xE03 (AP[2:1]=00) is privileged-access-only and
     * faults every unprivileged access; the Venus DMA engine behind this SMMU issues *unprivileged*
     * reads, while the Venus ARM9 firmware CPU's accesses are privileged. v131 live fault proved it:
     *   cb_fsr=0x80000408 (bit 3 FSR_PF, permission fault -- not TF)
     *   fsynr0=0x004e0003 (bit 5 PNU = 0: unprivileged, not privileged)
     *   cb_far =0x00000000260ed000 (the VCODEC ring we had mapped with the privileged leaf)
     * Linux maps all venus_ns DMA with ARM_LPAE_PTE_AP_UNPRIV for exactly this reason
     * (drivers/iommu/io-pgtable-arm.c:558-566). A650SmmuPageTable.h already ships both encodings
     * (kLeafPriv/kLeafUnpriv); IRIS2 video is the unprivileged one. */
    static constexpr UINT64 kDescTable = 0x3ull;
    static constexpr UINT64 kLeafUnpriv = 0xE43ull;
    static constexpr UINT64 kLeafApUnpriv = 0x40ull; /* AP[1]: EL0/EL1 read-write */
    static constexpr UINT64 kPageMask = 0x0000FFFFFFFFF000ull;

    /* Capacity. kMaxL3 * 2 MiB = 1 GiB of coverable IOVA (v137: 512 x 2 MiB, up from 128 x 2 MiB
     * = 256 MiB). The numbers come from the buffers a real session needs: 1080p H.264 is
     * ~150 MiB (SCRATCH 12 MiB + SCRATCH_1 9 MiB + 4.5 MiB OPB x N + 3.1 MiB DPB x N) and 4K is
     * ~500 MiB, so 256 MiB of coverable IOVA was one 4K session away from kErrTableFull.
     * Both tables are fixed-size on purpose: no allocation in this class (the whole object lives
     * in .bss, Iris2Device.cpp g_smmu, so this is .bss growth, never a constructor).
     *
     * v152: kMaxL3 is a *concurrent*, not a lifetime, bound. Unmap() now recycles an L3 as soon
     * as the last PTE in its 2 MiB window is cleared (MarkEmptyL3/ReleaseMarkedL3 below), which
     * is what a pooled 4K session needs: each surface is ~12.53 MiB = up to 7 L3 tables and a
     * session keeps ~20 of them live. Without the reclaim the 4th 4K video in a row failed
     * MapScatter() with kErrTableFull while every one of the 512 L3 tables was empty. */
    static constexpr UINT32 kMaxL2 = 4u;
    static constexpr UINT32 kMaxL3 = 1024u;
    /* v153: raised from 512/256 to 1024/512 (2 GiB concurrent coverable IOVA, 512 live ranges)
     * for 3-6 concurrent hardware sessions (e.g. Photos 4K main + 2-3 concurrent 4K thumbnails
     * = ~1.1-1.3 GiB peak live IOVA + RecomputeOutputSize transient). L3 pages are still allocated
     * on demand via ops_->alloc_page() and reclaimed on Unmap(); .bss growth is only +22 KiB. */
    static constexpr UINT32 kMaxMappings = 512u;
    static constexpr UINT32 kMaxJournal = 40u;
    static constexpr UINT32 kTlbPollTries = 1000u;

    bool Init(bool bypass_mode, const SmmuOps *ops = nullptr);
    int Map(UINT64 pa, UINT32 size, UINT32 *out_iova);
    /* Map `page_count` arbitrary 4 KiB-aligned physical pages into one contiguous IOVA slice.
     * Not supported in bypass mode (returns kErrArgument if bypass_ is true).
     *
     * This is what makes a 1080p/4K session possible on XNU: a 12 MiB SCRATCH or a 4.5 MiB OPB
     * does not have to be physically contiguous, only the *IOVA* is - and the Venus firmware only
     * ever sees the IOVA. Recorded as one Mapping (pa = page_pas[0], pages = page_count,
     * scatter = true), so Unmap(iova, page_count * kPageSize) releases it exactly like a
     * contiguous Map(). Every page_pas[i] must be 4 KiB aligned and non-zero.
     *
     * Errors: kErrNotInitialised (no/incomplete ops), kErrArgument (null list, zero count, null
     * out pointer, zero PA, or bypass mode), kErrUnaligned (page_pas[i] & (kPageSize-1) != 0),
     * kErrIovaExhausted, kErrTableFull (no free L2/L3 slot or no free mapping record). On any
     * failure every PTE written so far is cleared again and the IOVA slice is released, so a
     * refused call leaves no partial mapping behind. */
    int MapScatter(const UINT64 *page_pas, UINT32 page_count, UINT32 *out_iova);
    int Unmap(UINT32 iova, UINT32 size);
    void Teardown();

    int ContextBankIndex() const { return bank_; }
    int SmrIndex() const { return smr_; }
    bool IsBypass() const { return bypass_; }

    /* Diagnostics. */
    bool IsReady() const { return ready_; }
    UINT32 NumSmr() const { return num_smr_; }
    UINT32 NumCb() const { return num_cb_; }
    UINT32 CbBaseOffset() const { return cb_base_off_; }
    UINT64 RootPa() const { return root_.pa; }
    UINT32 LiveMappings() const { return map_count_; }
    UINT32 L3Tables() const { return l3_count_; }
    UINT32 L2Tables() const { return l2_count_; }
    bool JournalOverflowed() const { return journal_overflow_; }
    bool TeardownComplete() const { return !journal_overflow_; }
    bool TlbSyncLost() const { return tlb_lost_; }
    /* Why the last Init() returned false (kOk when it succeeded). */
    int LastInitError() const { return init_error_; }
    /* Snapshot of every fault register that can explain a VCODEC access fault: the per-bank
     * FSR/FAR/CBFSYNR0, the bank state (SCTLR/ACTLR), the GR0 global syndrome and the stream's
     * SMR/S2CR. False when the instance is not initialised (out is zeroed either way). */
    BOOL ReadFaultDiag(FaultDiag *out);

private:
    struct Journal {
        UINT64 off;
        UINT64 old;
        UINT8 width;
    };

    struct Mapping {
        UINT32 iova;
        UINT64 pa;      /* page_pas[0] for a scatter mapping */
        UINT32 pages;
        bool used;
        bool scatter;   /* MapScatter(): the pages are not contiguous from pa */
    };

    struct Table {
        void *va;
        UINT64 pa;
        bool used;
        UINT32 parent; /* l2: L1 index; l3: index into l2_ */
        UINT32 index;  /* l2: L2 index inside the L1 table; l3: L3 index inside the L2 table */
        /* v152: an empty L3 whose L2 descriptor is already zero, waiting only for the TLB/walk
         * cache invalidates to drain before its physical page may go back to the allocator. */
        bool reclaim;
    };

    bool Valid() const;
    UINT32 Read32(UINT64 off);
    void Write32Raw(UINT64 off, UINT32 val);
    void Write32Journaled(UINT64 off, UINT32 val);
    void Write64Journaled(UINT64 off, UINT64 val);
    void SyncTlb();
    void SyncGlobalTlb();
    bool BankBusy(UINT32 bank);
    int AllocTable(Table *table);
    void FreeTables();
    Table *EnsureL3(UINT32 iova);
    int MapPages(UINT32 iova, UINT64 pa, UINT32 pages);
    int MapScatterPages(UINT32 iova, const UINT64 *page_pas, UINT32 pages, UINT32 *out_written);
    int ClearPages(UINT32 iova, UINT32 pages);
    void MarkEmptyL3(UINT32 iova, UINT32 pages);
    void ReleaseMarkedL3();
    int AllocIova(UINT32 bytes, UINT32 align, UINT32 *out_iova);
    Mapping *FindMapping(UINT32 iova, UINT32 pages);
    bool AddMapping(UINT32 iova, UINT64 pa, UINT32 pages, bool scatter = false);

    const SmmuOps *ops_ = nullptr;
    bool ready_ = false;
    bool bypass_ = false;
    UINT32 num_smr_ = 0;
    UINT32 num_cb_ = 0;
    UINT32 cb_base_off_ = 0;
    UINT32 cursor_ = kIovaBase;
    INT32 bank_ = -1;
    INT32 smr_ = -1;

    Table root_ = {nullptr, 0, false, 0, 0, false};
    Table l2_[kMaxL2] = {};
    Table l3_[kMaxL3] = {};
    UINT32 l2_count_ = 0;
    UINT32 l3_count_ = 0;

    Mapping maps_[kMaxMappings] = {};
    UINT32 map_count_ = 0;

    Journal journal_[kMaxJournal] = {};
    UINT32 journal_count_ = 0;
    bool journal_overflow_ = false;
    bool tlb_lost_ = false;
    INT32 init_error_ = 0;
};

}  // namespace dagu_video

#endif  // UNIXNU_VIDEO_IRIS2SMMU_H

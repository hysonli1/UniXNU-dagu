// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2Smmu.cpp - apps_smmu stream/context-bank takeover and 32-bit IOVA window for IRIS2.
 * See Iris2Smmu.h for the register map, the ownership rules and the CB image citations.
 */
#include "Iris2Smmu.h"

#ifndef DAGU_VIDEO_HOST_TEST
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>
#endif

namespace dagu_video {
namespace {

constexpr UINT32 kPageSize = 0x1000u;
constexpr UINT64 kAbove4G = 0x100000000ull;
constexpr UINT32 kL1Entries = 512u;
constexpr UINT32 kL2Entries = 512u;
constexpr UINT32 kL3Entries = 512u;

UINT32 SmmuAlignUp(UINT32 v, UINT32 a)
{
    return (v + (a - 1u)) & ~(a - 1u);
}

#ifndef DAGU_VIDEO_HOST_TEST
/* apps_smmu is one 1 MiB window at 0x15000000; mapped once, uncached (every access is a
 * side-effecting register access or a poll read-after-write). */
volatile UINT8 *g_smmu_va = nullptr;
IOMemoryMap *g_smmu_map = nullptr;

volatile UINT8 *SmmuWindow()
{
    if (!g_smmu_va) {
        IODeviceMemory *m = IODeviceMemory::withRange(Iris2Smmu::kSmmuBase,
                                                      Iris2Smmu::kSmmuSize);
        if (!m) {
            return nullptr;
        }
        IOMemoryMap *map = m->map(kIOMapAnywhere);
        m->release();
        if (!map) {
            return nullptr;
        }
        g_smmu_map = map;
        g_smmu_va = reinterpret_cast<volatile UINT8 *>(map->getVirtualAddress());
    }
    return g_smmu_va;
}

UINT32 SmmuRead32Reg(void *, UINT64 off)
{
    volatile UINT8 *p = SmmuWindow();
    if (!p || off + 4u > Iris2Smmu::kSmmuSize) {
        return 0u;
    }
    return *reinterpret_cast<volatile UINT32 *>(p + off);
}

void SmmuWrite32Reg(void *, UINT64 off, UINT32 val)
{
    volatile UINT8 *p = SmmuWindow();
    if (!p || off + 4u > Iris2Smmu::kSmmuSize) {
        return;
    }
    *reinterpret_cast<volatile UINT32 *>(p + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

UINT64 SmmuRead64Reg(void *, UINT64 off)
{
    volatile UINT8 *p = SmmuWindow();
    if (!p || off + 8u > Iris2Smmu::kSmmuSize) {
        return 0u;
    }
    /* Two 32-bit accesses: a single 64-bit device read is not guaranteed to be supported by
     * this block (arm-smmu only ever does 32-bit accesses itself). */
    const UINT64 hi = *reinterpret_cast<volatile UINT32 *>(p + off + 4u);
    const UINT64 lo = *reinterpret_cast<volatile UINT32 *>(p + off);
    return (hi << 32) | lo;
}

void SmmuWrite64Reg(void *, UINT64 off, UINT64 val)
{
    volatile UINT8 *p = SmmuWindow();
    if (!p || off + 8u > Iris2Smmu::kSmmuSize) {
        return;
    }
    /* High word first, then the low word commits the value (CBA2R.RW64 guarantees the pair is
     * consumed as one 64-bit register). */
    *reinterpret_cast<volatile UINT32 *>(p + off + 4u) = UINT32(val >> 32);
    __asm__ volatile("dmb sy" ::: "memory");
    *reinterpret_cast<volatile UINT32 *>(p + off) = UINT32(val);
    __asm__ volatile("dsb sy" ::: "memory");
}

void SmmuCacheCleanVa(const void *va, UINT32 len)
{
    UINT64 ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const UINT64 line = UINT64(4u) << ((ctr >> 16) & 15u);
    const UINTPTR start = reinterpret_cast<UINTPTR>(va) & ~(line - 1ull);
    const UINTPTR end = reinterpret_cast<UINTPTR>(va) + len;
    for (UINTPTR a = start; a < end; a += line) {
        __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void *SmmuAllocPageReg(void *, UINT64 *out_pa)
{
    IOPhysicalAddress pa = 0;
    void *va = IOMallocContiguous(kPageSize, kPageSize, &pa);
    if (!va || pa == 0) {
        if (va) {
            IOFreeContiguous(va, kPageSize);
        }
        return nullptr;
    }
    UINT8 *bytes = reinterpret_cast<UINT8 *>(va);
    for (UINT32 i = 0; i < kPageSize; ++i) {
        bytes[i] = 0;
    }
    *out_pa = UINT64(pa);
    return va;
}

void SmmuFreePageReg(void *, void *va, UINT64)
{
    if (va) {
        IOFreeContiguous(va, kPageSize);
    }
}

void SmmuCacheCleanPage(void *, void *va, UINT32 len)
{
    if (va && len) {
        SmmuCacheCleanVa(va, len);
    }
}

constexpr Iris2Smmu::SmmuOps kSmmuKernelOps = {
    &SmmuRead32Reg, &SmmuWrite32Reg, &SmmuRead64Reg, &SmmuWrite64Reg,
    &SmmuAllocPageReg, &SmmuFreePageReg, &SmmuCacheCleanPage, nullptr};
#endif  // !DAGU_VIDEO_HOST_TEST

}  // namespace

bool Iris2Smmu::Valid() const
{
    return ready_ && ops_ && ops_->read32 && ops_->write32 && ops_->read64 && ops_->write64 &&
           ops_->alloc_page && ops_->free_page && ops_->cache_clean;
}

UINT32 Iris2Smmu::Read32(UINT64 off)
{
    return ops_->read32(ops_->ctx, off);
}

void Iris2Smmu::Write32Raw(UINT64 off, UINT32 val)
{
    ops_->write32(ops_->ctx, off, val);
}

void Iris2Smmu::Write32Journaled(UINT64 off, UINT32 val)
{
    if (journal_count_ < kMaxJournal) {
        journal_[journal_count_].off = off;
        journal_[journal_count_].old = UINT64(Read32(off));
        journal_[journal_count_].width = 4u;
        ++journal_count_;
    } else {
        journal_overflow_ = true;
    }
    ops_->write32(ops_->ctx, off, val);
}

void Iris2Smmu::Write64Journaled(UINT64 off, UINT64 val)
{
    if (journal_count_ < kMaxJournal) {
        journal_[journal_count_].off = off;
        journal_[journal_count_].old = ops_->read64(ops_->ctx, off);
        journal_[journal_count_].width = 8u;
        ++journal_count_;
    } else {
        journal_overflow_ = true;
    }
    ops_->write64(ops_->ctx, off, val);
}

/* One TLBIALL for our context bank then TLBSYNC; the status bit is the only completion
 * indication SMMUv2 gives. A lost sync is recorded, not fatal: the mapping is already correct,
 * but the caller must know the TLB may still hold a stale entry. */
void Iris2Smmu::SyncTlb()
{
    if (bank_ < 0) {
        return;
    }
    const UINT64 cb = UINT64(cb_base_off_) + UINT64(UINT32(bank_)) * UINT64(kPageSize);
    /* TLBIALL takes no operand (arm-smmu.c:1649 writes 0, not 1); 1 is a reserved encoding on
     * some SMMUv2 revisions and is ignored, so the old value silently skipped the invalidate. */
    Write32Raw(cb + kCbS1TlbiAll, 0u);
    Write32Raw(cb + kCbTlbSync, 0u);
    for (UINT32 i = 0; i < kTlbPollTries; ++i) {
        if ((Read32(cb + kCbTlbStatus) & 1u) == 0u) {
            return;
        }
    }
    tlb_lost_ = true;
}

/* GR0 global invalidate: TLBIALLNSNH drops every non-secure non-hyp stage-1 entry *and* the
 * walk caches, which is the only way a QSMMU-v500 drops negative/old L2/L3 walk results
 * (arm-smmu.c:4912 arm_smmu_tlb_inv_context, :6437-6441 qcom_smmu_cfg unmap path). A per-bank
 * S1_TLBIALL alone leaves the walk cache stale, which is exactly the v130 failure mode. */
void Iris2Smmu::SyncGlobalTlb()
{
    Write32Raw(kRegGr0TlbiAllNsnh, 0xFFFFFFFFu);
    Write32Raw(kRegGr0TlbGSync, 0u);
    for (UINT32 i = 0; i < kTlbPollTries; ++i) {
        if ((Read32(kRegGr0TlbGStatus) & 1u) == 0u) {
            return;
        }
    }
    tlb_lost_ = true;
}

/* Snapshot everything that can explain an SMMU fault. Read-only: no journal, no invalidation, so
 * it is safe to call from a fault handler or a post-mortem path. */
BOOL Iris2Smmu::ReadFaultDiag(FaultDiag *out)
{
    if (!out) {
        return false;
    }
    *out = FaultDiag{};
    if (!Valid() || bank_ < 0 || smr_ < 0) {
        return false;
    }
    const UINT64 cb = UINT64(cb_base_off_) + UINT64(UINT32(bank_)) * UINT64(kPageSize);
    out->cb_fsr = Read32(cb + kCbFsr);
    out->cb_far = ops_->read64(ops_->ctx, cb + kCbFar);
    out->cb_fsynr0 = Read32(cb + kCbFsynr0);
    out->cb_sctlr = Read32(cb + kCbSctlr);
    out->cb_actlr = Read32(cb + kCbActlr);
    out->gr0_gfsr = Read32(kRegGr0Gfsr);
    out->gr0_gfsynr0 = Read32(kRegGr0Gfsynr0);
    out->gr0_gfsynr1 = Read32(kRegGr0Gfsynr1);
    out->gr0_gfsynr2 = Read32(kRegGr0Gfsynr2);
    out->smr_val = Read32(kRegSmrBase + 4ull * UINT64(UINT32(smr_)));
    out->s2cr_val = Read32(kRegS2crBase + 4ull * UINT64(UINT32(smr_)));
    return true;
}

bool Iris2Smmu::BankBusy(UINT32 bank)
{
    if (bank + 1u >= num_cb_) {
        return true; /* NUMCB-1: the shared bypass bank, never ours */
    }
    const UINT64 cb = UINT64(cb_base_off_) + UINT64(bank) * UINT64(kPageSize);
    const UINT32 cbar = Read32(kRegCbarBase + 4ull * UINT64(bank));
    const UINT32 sctlr = Read32(cb + kCbSctlr);
    const UINT64 ttbr0 = ops_->read64(ops_->ctx, cb + kCbTtbr0);

    if ((sctlr & kSctlrM) != 0u) {
        return true; /* translating right now */
    }
    if ((ttbr0 & kPageMask) != 0u) {
        return true; /* a stage-1 table is installed */
    }
    if ((cbar & kCbarVmidMask) != 0u) {
        return true; /* a stage-2 owner assigned this bank a VMID */
    }
    const UINT32 type = (cbar >> kCbarTypeShift) & kCbarTypeMask;
    if (type == 2u || type == 3u) {
        return true; /* CBAR encodes a stage-2 fault/translate intent */
    }
    return false;
}

int Iris2Smmu::AllocTable(Table *table)
{
    UINT64 pa = 0;
    void *va = ops_->alloc_page(ops_->ctx, &pa);
    if (!va || pa == 0u) {
        return kErrNoMemory;
    }
    table->va = va;
    table->pa = pa;
    table->used = true;
    table->parent = 0;
    table->index = 0;
    table->reclaim = false;
    /* The allocator hands back a page that is zeroed in the CPU cache, not yet in DRAM. Its PA is
     * about to be written into TTBR0 / an L1 / an L2 descriptor, and the walker reads DRAM: clean
     * to PoC first or the walk can observe stale contents and fault (v130 ERRLOG2 divergence). */
    ops_->cache_clean(ops_->ctx, table->va, kPageSize);
    return kOk;
}

/* Release every table this instance still holds. A page that Unmap() already reclaimed is not
 * reachable from here: ReleaseMarkedL3() takes the slot out of l3_ *and* decrements l3_count_ in
 * the same step that returns the page, so the array never contains a freed page and no L3 can be
 * freed twice. */
void Iris2Smmu::FreeTables()
{
    for (UINT32 i = 0; i < l3_count_; ++i) {
        if (l3_[i].used) {
            ops_->free_page(ops_->ctx, l3_[i].va, l3_[i].pa);
            l3_[i] = Table{nullptr, 0, false, 0, 0, false};
        }
    }
    for (UINT32 i = 0; i < l2_count_; ++i) {
        if (l2_[i].used) {
            ops_->free_page(ops_->ctx, l2_[i].va, l2_[i].pa);
            l2_[i] = Table{nullptr, 0, false, 0, 0, false};
        }
    }
    if (root_.used) {
        ops_->free_page(ops_->ctx, root_.va, root_.pa);
        root_ = Table{nullptr, 0, false, 0, 0, false};
    }
    l2_count_ = 0;
    l3_count_ = 0;
}

/* ------------------------------------------------------------------------------------ INIT --- */
bool Iris2Smmu::Init(bool bypass_mode, const SmmuOps *ops)
{
    ready_ = false;
    bypass_ = bypass_mode;
    bank_ = -1;
    smr_ = -1;
    ops_ = nullptr;
    journal_count_ = 0;
    journal_overflow_ = false;
    tlb_lost_ = false;
    init_error_ = kOk;
    map_count_ = 0;
    /* The records are the allocator's only view of what is live (AllocIova), so they must be
     * empty before the first Map(). A previous Teardown() leaves used==true behind it, and a
     * second Init() on the same object would then find "everything allocated" and hand out
     * nothing. Cleared here rather than in Teardown() so the state is correct for a fresh object
     * in .bss too (which is never constructed). */
    for (UINT32 i = 0; i < kMaxMappings; ++i) {
        maps_[i] = Mapping{0u, 0u, 0u, false, false};
    }
    l2_count_ = 0;
    l3_count_ = 0;
    cursor_ = kIovaBase;
    root_ = Table{nullptr, 0, false, 0, 0, false};

    if (ops) {
        if (!ops->read32 || !ops->write32 || !ops->read64 || !ops->write64 || !ops->alloc_page ||
            !ops->free_page || !ops->cache_clean) {
            init_error_ = kErrArgument;
            return false;
        }
        ops_ = ops;
    } else {
#ifndef DAGU_VIDEO_HOST_TEST
        ops_ = &kSmmuKernelOps;
#else
        init_error_ = kErrArgument;
        return false; /* host builds must inject SmmuOps */
#endif
    }

    const UINT32 idr0 = Read32(kRegIdr0);
    const UINT32 idr1 = Read32(kRegIdr1);
    const UINT32 idr2 = Read32(kRegIdr2);

    num_smr_ = idr0 & kIdr0NumSmrMask;
    num_cb_ = idr1 & kIdr1NumCbMask;
    const UINT32 ndxb = (idr1 >> kIdr1NumPagesShift) & kIdr1NumPagesMask;
    cb_base_off_ = (1u << (ndxb + 1u)) * kPageSize;

    if ((idr0 & kIdr0S1Ts) == 0u || (idr0 & kIdr0Exids) != 0u || (idr2 & kIdr2Ptfs4K) == 0u ||
        num_smr_ < 1u || num_cb_ < 2u ||
        UINT64(cb_base_off_) + UINT64(num_cb_) * kPageSize > UINT64(kSmmuSize)) {
        init_error_ = kErrGeometry;
        ops_ = nullptr;
        return false;
    }

    /* 1. SMR scan: refuse if our stream is already mapped (we would be stealing somebody else's
     * context bank), otherwise take the first free slot. Matching is mask-aware, the way the DT
     * describes the stream: (smr_sid ^ 0x2100) & ~smr_mask == 0. */
    for (UINT32 i = 0; i < num_smr_; ++i) {
        const UINT32 smr = Read32(kRegSmrBase + 4ull * UINT64(i));
        if ((smr & kSmrValid) == 0u) {
            if (smr_ < 0) {
                smr_ = INT32(i);
            }
            continue;
        }
        const UINT32 mask = (smr >> kSmrMaskShift) & kSmrSidMask;
        if ((((smr & kSmrSidMask) ^ kSidVenusNs) & ~mask) == 0u) {
            ops_ = nullptr;
            smr_ = -1;
            init_error_ = kErrStreamInUse;
            return false; /* kErrStreamInUse */
        }
    }
    if (smr_ < 0) {
        init_error_ = kErrNoSmr;
        ops_ = nullptr;
        return false; /* kErrNoSmr */
    }

    /* 2. Which banks are routed to by *any* S2CR. Every slot is inspected, not only the ones
     * whose SMR is VALID: Linux writes S2CR before SMR, so a TRANSLATE S2CR with an invalid SMR
     * is a pair somebody is in the middle of installing. */
    UINT64 used[4] = {0u, 0u, 0u, 0u};
    for (UINT32 i = 0; i < num_smr_; ++i) {
        const UINT32 s2cr = Read32(kRegS2crBase + 4ull * UINT64(i));
        const UINT32 type = (s2cr >> kS2crTypeShift) & kS2crTypeMask;
        const UINT32 rest = s2cr & ~(kS2crTypeMask << kS2crTypeShift);
        if (type == kS2crTypeTranslate && rest != 0u) {
            const UINT32 bank = s2cr & kS2crCbndxMask;
            if (bank < 256u) {
                used[bank / 64u] |= (1ull << (bank % 64u));
            }
        }
    }

    /* 3. Bank scan from the tail down: the firmware allocates low-to-high, and the very top bank
     * is the reservation handled inside BankBusy(). */
    INT32 chosen = -1;
    for (UINT32 n = num_cb_ - 1u; n >= 1u; --n) {
        const UINT32 bank = n - 1u;
        if ((used[bank / 64u] & (1ull << (bank % 64u))) != 0u) {
            continue;
        }
        if (BankBusy(bank)) {
            continue;
        }
        chosen = INT32(bank);
        break;
    }
    if (chosen < 0) {
        init_error_ = kErrNoBank;
        ops_ = nullptr;
        return false; /* kErrNoBank */
    }
    bank_ = chosen;

    /* 4. Context bank image. A private translating bank needs a stage-1 table; a bypass bank
     * needs none. CBA2R.VA64 goes first because it is what makes the 64-bit TTBR0 write legal. */
    if (!bypass_) {
        if (AllocTable(&root_) != kOk) {
            init_error_ = kErrNoMemory;
            ops_ = nullptr;
            bank_ = -1;
            return false;
        }
    }
    const UINT64 cb = UINT64(cb_base_off_) + UINT64(UINT32(bank_)) * UINT64(kPageSize);
    Write32Journaled(kRegCba2rBase + 4ull * UINT64(UINT32(bank_)), kCba2rVa64);
    Write32Journaled(kRegCbarBase + 4ull * UINT64(UINT32(bank_)),
                     bypass_ ? kCbarBypass : kCbarTranslate);
    if (!bypass_) {
        /* A CB_FSR left over from the previous owner (or from a probe read at handoff) would be
         * reported as *our* fault and can mask the first real one. CB_FSR is write-1-to-clear, so
         * writing back exactly the bits that read set clears them. Not journaled: it is a W1C
         * status latch, and restoring stale bits on Teardown would be wrong. */
        const UINT32 fsr = Read32(cb + kCbFsr);
        if (fsr != 0u) {
            Write32Raw(cb + kCbFsr, fsr);
        }
        Write32Journaled(cb + kCbTtbcr2, kTtbcr2Value);
        Write32Journaled(cb + kCbTtbcr, kTtbcrT0sz32);
        Write64Journaled(cb + kCbTtbr0, root_.pa);
        Write32Journaled(cb + kCbMair0, kMair0Value);
        Write32Journaled(cb + kCbMair1, 0u);
        /* CBn_ACTLR carries the block's qcom,actlr (0x103): without it the bank's walker/stream
         * behaviour diverges from the firmware's own image already programmed on this silicon. */
        Write32Journaled(cb + kCbActlr, kActlrVenus);
        Write32Journaled(cb + kCbSctlr, kSctlrTranslate);
    } else {
        Write32Journaled(cb + kCbSctlr, kSctlrBypass);
    }
    SyncTlb();

    /* 5. Expose the stream: S2CR first, SMR (which carries VALID) last. Never TYPE=BYPASS:
     * it reads back as FAULT on this family. */
    const UINT32 s2cr = (kS2crTypeTranslate << kS2crTypeShift) |
                          (kS2crShcfgNsh << kS2crShcfgShift) |
                          (UINT32(bank_) & kS2crCbndxMask);
    Write32Journaled(kRegS2crBase + 4ull * UINT64(UINT32(smr_)), s2cr);
    const UINT32 smr = kSmrValid | ((kSidMask & kSmrSidMask) << kSmrMaskShift) |
                         (kSidVenusNs & kSmrSidMask);
    Write32Journaled(kRegSmrBase + 4ull * UINT64(UINT32(smr_)), smr);

    /* 6. The stream is live now. Invalidate our bank's TLB *and* the global walk cache, the same
     * pair Linux issues before it lets a stream run (arm-smmu.c:4912 + the TLBIALLNSNH in
     * package/Wifi/DaguWifiPhaseB.h:71): a stale walk-cache entry for the L2/L3 we just built is
     * indistinguishable from an unmapped page and shows up as an unrecoverable access fault. */
    SyncTlb();
    if (!bypass_) {
        SyncGlobalTlb();
    }

    ready_ = true;
    return true;
}

/* ------------------------------------------------------------------------------- PAGE TABLE --- */
Iris2Smmu::Table *Iris2Smmu::EnsureL3(UINT32 iova)
{
    if (!root_.used || !root_.va) {
        return nullptr;
    }
    const UINT32 l1i = (iova >> 30) & (kL1Entries - 1u);
    const UINT32 l2i = (iova >> 21) & (kL2Entries - 1u);
    UINT64 *root = reinterpret_cast<UINT64 *>(root_.va);

    UINT32 l2slot = 0;
    while (l2slot < l2_count_ && l2_[l2slot].parent != l1i) {
        ++l2slot;
    }
    if (l2slot == l2_count_) {
        if (l2_count_ >= kMaxL2) {
            return nullptr;
        }
        Table *t = &l2_[l2_count_];
        if (AllocTable(t) != kOk) {
            return nullptr;
        }
        t->parent = l1i;
        root[l1i] = kDescTable | (t->pa & kPageMask);
        ops_->cache_clean(ops_->ctx, root_.va, kPageSize);
        ++l2_count_;
    }
    Table &l2 = l2_[l2slot];
    UINT64 *l2t = reinterpret_cast<UINT64 *>(l2.va);

    UINT32 l3slot = 0;
    while (l3slot < l3_count_ &&
           !(l3_[l3slot].parent == l2slot && l3_[l3slot].index == l2i)) {
        ++l3slot;
    }
    if (l3slot == l3_count_) {
        if (l3_count_ >= kMaxL3) {
            return nullptr;
        }
        Table *t = &l3_[l3_count_];
        if (AllocTable(t) != kOk) {
            return nullptr;
        }
        t->parent = l2slot;
        t->index = l2i;
        l2t[l2i] = kDescTable | (t->pa & kPageMask);
        ops_->cache_clean(ops_->ctx, l2.va, kPageSize);
        ++l3_count_;
    }
    return &l3_[l3slot];
}

int Iris2Smmu::MapPages(UINT32 iova, UINT64 pa, UINT32 pages)
{
    /* Batched PoC clean. The walker reads DRAM, so every touched L3 page has to be cleaned before
     * the mapping is used - but cleaning per *PTE* meant one `dc civac` loop over a full 4 KiB page
     * per 4 KiB of IOVA: 3000 of them for a 12 MiB SCRATCH, and ~100k for one 4K session, all of
     * it with interrupts off on the Venus bring-up path. Entries only become visible to the SMMU
     * after the SyncTlb()/SyncGlobalTlb() at the end of the caller, so cleaning once when the loop
     * *leaves* an L3 table (plus once after it finishes) is equivalent and up to 512x cheaper. */
    Table *last_l3 = nullptr;
    for (UINT32 i = 0; i < pages; ++i) {
        const UINT32 va = iova + i * kPageSize;
        Table *l3 = EnsureL3(va);
        if (!l3) {
            return kErrTableFull;
        }
        if (l3 != last_l3) {
            if (last_l3) {
                ops_->cache_clean(ops_->ctx, last_l3->va, kPageSize);
            }
            last_l3 = l3;
        }
        UINT64 *table = reinterpret_cast<UINT64 *>(l3->va);
        /* kLeafUnpriv (AP[1] set): the VCODEC DMA engine reads unprivileged; a privileged-only leaf
         * raises FSR_PF/PNU=0 on first touch (v131 cb_fsr=0x80000408 fsynr0=0x004e0003). */
        table[(va >> 12) & (kL3Entries - 1u)] = kLeafUnpriv | ((pa + UINT64(i) * kPageSize) &
                                                              kPageMask);
    }
    if (last_l3) {
        ops_->cache_clean(ops_->ctx, last_l3->va, kPageSize);
    }
    return kOk;
}

/* Same job as MapPages(), but every IOVA page gets its own physical page from the caller's list.
 * `*out_written` reports how many PTEs were actually written, so the caller can roll a partially
 * built range back cleanly. No scattered PA needs to be contiguous with any other, nor with
 * page_pas[0]. */
int Iris2Smmu::MapScatterPages(UINT32 iova, const UINT64 *page_pas, UINT32 pages,
                               UINT32 *out_written)
{
    Table *last_l3 = nullptr;
    UINT32 written = 0;
    int st = kOk;
    for (UINT32 i = 0; i < pages; ++i) {
        const UINT32 va = iova + i * kPageSize;
        Table *l3 = EnsureL3(va);
        if (!l3) {
            st = kErrTableFull;
            break;
        }
        if (l3 != last_l3) {
            if (last_l3) {
                ops_->cache_clean(ops_->ctx, last_l3->va, kPageSize);
            }
            last_l3 = l3;
        }
        UINT64 *table = reinterpret_cast<UINT64 *>(l3->va);
        table[(va >> 12) & (kL3Entries - 1u)] = kLeafUnpriv | (page_pas[i] & kPageMask);
        ++written;
    }
    if (last_l3) {
        ops_->cache_clean(ops_->ctx, last_l3->va, kPageSize);
    }
    if (out_written) {
        *out_written = written;
    }
    return st;
}

int Iris2Smmu::ClearPages(UINT32 iova, UINT32 pages)
{
    /* Batched the same way as MapPages(): one clean per L3 table touched (plus one at the end)
     * instead of one per PTE. Unmap of a 16 MiB scatter mapping is 8 cleans, not 4000. */
    Table *last_l3 = nullptr;
    for (UINT32 i = 0; i < pages; ++i) {
        const UINT32 va = iova + i * kPageSize;
        const UINT32 l1i = (va >> 30) & (kL1Entries - 1u);
        const UINT32 l2i = (va >> 21) & (kL2Entries - 1u);
        UINT32 l2slot = 0;
        while (l2slot < l2_count_ && l2_[l2slot].parent != l1i) {
            ++l2slot;
        }
        if (l2slot == l2_count_) {
            continue;
        }
        UINT32 l3slot = 0;
        while (l3slot < l3_count_ &&
               !(l3_[l3slot].parent == l2slot && l3_[l3slot].index == l2i)) {
            ++l3slot;
        }
        if (l3slot == l3_count_) {
            continue;
        }
        if (&l3_[l3slot] != last_l3) {
            if (last_l3) {
                ops_->cache_clean(ops_->ctx, last_l3->va, kPageSize);
            }
            last_l3 = &l3_[l3slot];
        }
        UINT64 *table = reinterpret_cast<UINT64 *>(l3_[l3slot].va);
        table[(va >> 12) & (kL3Entries - 1u)] = 0u;
    }
    if (last_l3) {
        ops_->cache_clean(ops_->ctx, last_l3->va, kPageSize);
    }
    return kOk;
}

/* --------------------------------------------------------- EMPTY-L3 RECLAIM (v152) --- */
/* Why: one 4K IOSurface is 3060 pages = 12.53 MiB, which straddles up to 7 L3 tables, and a
 * pooled 4K session keeps ~20 of them mapped at once (~121 L3 tables). Clearing the leaves was
 * all Unmap() ever did, so those tables stayed allocated for the lifetime of the instance and
 * the 4th 4K video in a row failed MapScatter() with kErrTableFull on kMaxL3 = 512 - while every
 * single one of them was empty.
 *
 * HARDWARE ORDERING - the reason this is two functions instead of one:
 *   1. ClearPages() (caller) zeroes the target PTEs and batch-cleans them to PoC;
 *   2. MarkEmptyL3() zeroes the *parent L2 descriptor* of an all-zero L3 and cleans that L2 page,
 *      so no walk started after this point can find the table at all - but it only *marks* it;
 *   3. the caller issues SyncTlb() + SyncGlobalTlb(): TLBIALLNSNH is the only thing that drops
 *      QSMMU-v500 walk-cache entries, and a cached walk result is a live reference to the L3 page
 *      even though every PTE in it reads 0;
 *   4. ReleaseMarkedL3() runs only after both TLB status polls drained, and only there does the
 *      physical page go back to the allocator. Freeing at step 2 would hand back a page the
 *      walker can still dereference: whatever allocates it next (another buffer's L3, an
 *      unrelated page) would then be walked as a page table.
 *
 * Safety of the all-zero test: the L3 of a 2 MiB window is shared by every mapping that touches
 * it, so an Unmap that clears only part of the range leaves the survivors' PTEs non-zero and the
 * table is kept. Only a table with no live leaf at all is reclaimed, and its L2 descriptor is
 * dropped before its page is released - so no live descriptor ever points at a freed page. */
void Iris2Smmu::MarkEmptyL3(UINT32 iova, UINT32 pages)
{
    const UINT64 start = UINT64(iova);
    const UINT64 end = start + UINT64(pages) * UINT64(kPageSize);
    const UINT64 span = UINT64(kL3Entries) * UINT64(kPageSize); /* 2 MiB per L3 */
    UINT32 touched[kMaxL2] = {};
    UINT32 touched_count = 0;

    for (UINT32 slot = 0; slot < l3_count_; ++slot) {
        Table &l3 = l3_[slot];
        if (!l3.used || !l3.va || l3.reclaim || l3.parent >= l2_count_ || l3.index >= kL2Entries) {
            continue;
        }
        Table &l2 = l2_[l3.parent];
        if (!l2.used || !l2.va) {
            continue;
        }
        /* The 2 MiB window this L3 covers: L1 index from its L2 parent, L2 index from l3.index. */
        const UINT64 base = (UINT64(l2.parent) << 30) | (UINT64(l3.index) << 21);
        if (base >= end || start >= base + span) {
            continue; /* this Unmap never touched that window */
        }
        const UINT64 *ptes = reinterpret_cast<const UINT64 *>(l3.va);
        bool empty = true;
        for (UINT32 i = 0; i < kL3Entries; ++i) {
            if (ptes[i] != 0u) {
                empty = false; /* another live mapping shares this 2 MiB range */
                break;
            }
        }
        if (!empty) {
            continue;
        }
        reinterpret_cast<UINT64 *>(l2.va)[l3.index] = 0u;
        bool seen = false;
        for (UINT32 i = 0; i < touched_count; ++i) {
            if (touched[i] == l3.parent) {
                seen = true;
                break;
            }
        }
        if (!seen && touched_count < kMaxL2) {
            touched[touched_count++] = l3.parent;
        }
        l3.reclaim = true;
    }

    /* One clean per L2 that lost a descriptor, never one per entry: the walker reads DRAM, so the
     * zeroed descriptor has to be visible before the invalidates the caller is about to issue. */
    for (UINT32 i = 0; i < touched_count; ++i) {
        ops_->cache_clean(ops_->ctx, l2_[touched[i]].va, kPageSize);
    }
}

/* Step 4 of MarkEmptyL3()'s header: the TLB and the walk cache no longer reference any marked L3,
 * so the pages can go. swap-remove keeps l3_ dense for EnsureL3()'s linear scan; an entry stores
 * only its L2 slot and L2 index, never its own position, so no other element needs fixing up.
 * The slot is taken out of the array *before* the page is freed, so no code path (this one,
 * FreeTables() or a later Teardown()) can ever free the same page twice. */
void Iris2Smmu::ReleaseMarkedL3()
{
    UINT32 slot = 0;
    while (slot < l3_count_) {
        if (!l3_[slot].reclaim) {
            ++slot;
            continue;
        }
        void *va = l3_[slot].va;
        const UINT64 pa = l3_[slot].pa;
        l3_[slot] = l3_[l3_count_ - 1u];
        --l3_count_;
        l3_[l3_count_] = Table{nullptr, 0, false, 0, 0, false};
        ops_->free_page(ops_->ctx, va, pa);
        /* no ++slot: the element swapped into this position has not been examined yet */
    }
}

/* -------------------------------------------------------------------------- IOVA ALLOCATOR --- */
/* First-fit allocation over [kIovaBase, kIovaLimit) driven by the *live* mapping records.
 *
 * Why not the old monotonic `cursor_`: map/unmap is not 1:1 any more. One 1080p session maps
 * ~150 MiB of buffers and frees them on stop; at 4K it is ~500 MiB. A monotonic cursor leaks the
 * window a session at a time (3.1 GiB / 500 MiB = 6 sessions) and after that every Map() returns
 * kErrIovaExhausted for good even though nothing is mapped - which is exactly "works on the first
 * playback, fails on the second". First fit over the live records makes the window reusable and
 * still deterministic: the very first allocation lands exactly on kIovaBase (0x25800000 is 2 MiB
 * aligned), which is the ucregion address the firmware expects, and back-to-back map/free cycles
 * hand back the same IOVA every time.
 *
 * `align` is rounded up to a power of two, never below kPageSize. The search is O(kMaxMappings)
 * per gap and converges monotonically (each iteration jumps past at least one live range), so the
 * worst case is bounded by the number of live mappings - no loops that can spin. */
int Iris2Smmu::AllocIova(UINT32 bytes, UINT32 align, UINT32 *out_iova)
{
    if (!out_iova || bytes == 0u) {
        return kErrArgument;
    }
    UINT32 a = kPageSize;
    while (a < align && a != 0u) {
        a <<= 1;
    }
    if (a == 0u) {
        return kErrArgument; /* align did not converge to a power of two */
    }
    const UINT64 limit = UINT64(kIovaLimit);
    const UINT64 align64 = UINT64(a);
    const UINT64 bytes64 = UINT64(bytes);
    if (bytes64 > limit - UINT64(kIovaBase)) {
        return kErrIovaExhausted; /* cannot fit the window at all, whatever is mapped */
    }

    UINT64 cand = (UINT64(kIovaBase) + (align64 - 1u)) & ~(align64 - 1u);
    while (cand + bytes64 <= limit) {
        bool hit = false;
        UINT64 next = cand;
        for (UINT32 i = 0; i < kMaxMappings; ++i) {
            const Mapping &m = maps_[i];
            if (!m.used) {
                continue;
            }
            const UINT64 start = UINT64(m.iova);
            const UINT64 end = start + UINT64(m.pages) * UINT64(kPageSize);
            if (cand < end && start < cand + bytes64) {
                if (end > next) {
                    next = end;
                }
                hit = true;
            }
        }
        if (!hit) {
            *out_iova = UINT32(cand);
            /* High-water mark only: nothing allocates from cursor_ any more, but keeping it
             * meaningful preserves the "sequential layout" reading of a fresh session's maps. */
            cursor_ = UINT32(cand + bytes64);
            return kOk;
        }
        /* At least one live range overlapped: restart just past the furthest end we hit. */
        cand = (next + (align64 - 1u)) & ~(align64 - 1u);
    }
    return kErrIovaExhausted;
}

/* -------------------------------------------------------------------------------- MAPPINGS --- */
bool Iris2Smmu::AddMapping(UINT32 iova, UINT64 pa, UINT32 pages, bool scatter)
{
    if (map_count_ >= kMaxMappings) {
        return false;
    }
    for (UINT32 i = 0; i < kMaxMappings; ++i) {
        if (!maps_[i].used) {
            maps_[i].iova = iova;
            maps_[i].pa = pa;
            maps_[i].pages = pages;
            maps_[i].used = true;
            maps_[i].scatter = scatter;
            ++map_count_;
            return true;
        }
    }
    return false;
}

Iris2Smmu::Mapping *Iris2Smmu::FindMapping(UINT32 iova, UINT32 pages)
{
    for (UINT32 i = 0; i < kMaxMappings; ++i) {
        Mapping &m = maps_[i];
        if (!m.used) {
            continue;
        }
        const UINT64 start = m.iova;
        const UINT64 end = start + UINT64(m.pages) * kPageSize;
        if (iova >= start && (UINT64(iova) + UINT64(pages) * kPageSize) <= end) {
            return &m;
        }
    }
    return nullptr;
}

int Iris2Smmu::Map(UINT64 pa, UINT32 size, UINT32 *out_iova)
{
    if (!Valid()) {
        return kErrNotInitialised;
    }
    if (!out_iova || size == 0u) {
        return kErrArgument;
    }
    if ((pa & (kPageSize - 1u)) != 0u) {
        return kErrUnaligned;
    }
    const UINT32 bytes = SmmuAlignUp(size, kPageSize);
    if (bytes < size) {
        return kErrArgument; /* size + page rounding overflowed */
    }
    const UINT32 pages = bytes / kPageSize;

    if (bypass_) {
        if (pa + UINT64(bytes) > kAbove4G) {
            return kErrAbove4G; /* no translation available in bypass mode */
        }
        if (!AddMapping(UINT32(pa), pa, pages)) {
            return kErrTableFull;
        }
        *out_iova = UINT32(pa);
        return kOk;
    }

    UINT32 iova = 0;
    const int ast = AllocIova(bytes, kPageSize, &iova);
    if (ast != kOk) {
        return ast;
    }

    const int st = MapPages(iova, pa, pages);
    if (st != kOk) {
        (void)ClearPages(iova, pages);
        SyncTlb();
        SyncGlobalTlb();
        return st;
    }
    if (!AddMapping(iova, pa, pages)) {
        (void)ClearPages(iova, pages);
        SyncTlb();
        SyncGlobalTlb();
        return kErrTableFull;
    }
    SyncTlb();
    SyncGlobalTlb();
    *out_iova = iova;
    return kOk;
}

/* Scatter-gather map: `page_count` arbitrary 4 KiB pages behind one contiguous IOVA slice.
 *
 * This is the whole point of v137. On XNU the 150 MiB (1080p) / 500 MiB (4K) of DMA buffers the
 * Venus firmware needs cannot be satisfied by a physically contiguous allocation: the
 * IOMallocContiguous() path fragments and fails long before 12 MiB, let alone 500 MiB. The
 * firmware only ever dereferences the 32-bit IOVA (HFI 4xx address fields are u32), so the *IOVA*
 * has to be contiguous and the physical pages behind it can be whatever the VM subsystem hands
 * out. One Mapping record covers the whole run, so Unmap() needs no scatter-specific path. */
int Iris2Smmu::MapScatter(const UINT64 *page_pas, UINT32 page_count, UINT32 *out_iova)
{
    if (!Valid()) {
        return kErrNotInitialised;
    }
    if (!page_pas || page_count == 0u || !out_iova) {
        return kErrArgument;
    }
    if (bypass_) {
        /* Bypass means "IOVA is the PA": a scatter list has no single PA to hand back, and
         * pretending page_pas[0] speaks for the whole range would silently alias memory. */
        return kErrArgument;
    }
    /* Validate the entire list before touching a page table: a rejected call must never leave
     * half a mapping behind. A zero PA would point a leaf at the SMMU's own registers; an
     * unaligned PA would make one leaf cover two physical pages. */
    for (UINT32 i = 0; i < page_count; ++i) {
        const UINT64 pa = page_pas[i];
        if (pa == 0u) {
            return kErrArgument;
        }
        if ((pa & (kPageSize - 1u)) != 0u) {
            return kErrUnaligned;
        }
    }
    const UINT64 bytes64 = UINT64(page_count) * UINT64(kPageSize);
    if (bytes64 > UINT64(kIovaLimit) - UINT64(kIovaBase)) {
        return kErrIovaExhausted;
    }

    UINT32 iova = 0;
    const int ast = AllocIova(UINT32(bytes64), kPageSize, &iova);
    if (ast != kOk) {
        return ast;
    }

    UINT32 written = 0;
    const int st = MapScatterPages(iova, page_pas, page_count, &written);
    if (st != kOk) {
        /* kErrTableFull: the L2/L3 budget ran out part way through. Drop the PTEs that did land
         * (ClearPages() ignores pages with no table) and invalidate, so the failed range is
         * indistinguishable from one that was never mapped. The IOVA was never recorded, so it is
         * free again for the next caller. */
        (void)ClearPages(iova, written);
        SyncTlb();
        SyncGlobalTlb();
        return st;
    }
    if (!AddMapping(iova, page_pas[0], page_count, true)) {
        (void)ClearPages(iova, page_count);
        SyncTlb();
        SyncGlobalTlb();
        return kErrTableFull;
    }
    SyncTlb();
    SyncGlobalTlb();
    *out_iova = iova;
    return kOk;
}

int Iris2Smmu::Unmap(UINT32 iova, UINT32 size)
{
    if (!Valid()) {
        return kErrNotInitialised;
    }
    if (size == 0u) {
        return kErrArgument;
    }
    const UINT32 bytes = SmmuAlignUp(size, kPageSize);
    if (bytes < size) {
        return kErrArgument;
    }
    const UINT32 pages = bytes / kPageSize;

    Mapping *m = FindMapping(iova, pages);
    if (!m) {
        return kErrNoMapping;
    }

    /* Work out the record shape first: a middle cut cannot be represented in one record, so it
     * is refused before anything is written (a half-unmapped range with a stale record would be
     * worse than a clean refusal). */
    enum { kWhole, kHead, kTail } shape = kWhole;
    if (iova != m->iova || pages != m->pages) {
        if (iova == m->iova) {
            shape = kHead;
        } else if (UINT64(iova) + UINT64(bytes) ==
                   UINT64(m->iova) + UINT64(m->pages) * kPageSize) {
            shape = kTail;
        } else {
            return kErrNoMapping;
        }
    }

    if (!bypass_) {
        const int st = ClearPages(iova, pages);
        if (st != kOk) {
            return st;
        }
        /* v152: reclaim starts here but must NOT finish here. MarkEmptyL3() drops the parent L2
         * descriptor of every L3 table this range emptied (so a walk started from now on cannot
         * find the table), SyncTlb/SyncGlobalTlb drop the walk results that are already cached,
         * and only after both status polls drained is the page handed back - see MarkEmptyL3()'s
         * header for why freeing any earlier corrupts whoever gets the page next. */
        MarkEmptyL3(iova, pages);
        SyncTlb();
        /* Not just the per-bank invalidate: a cleared leaf can still be served from the QSMMU-v500
         * walk cache, which only the global TLBIALLNSNH drops. Without this an unmap followed by a
         * map of a different PA at the same IOVA (exactly what the buffer pool does) can hand the
         * firmware the *old* page - a silent corruption, not a fault. arm-smmu's qcom unmap path
         * issues both (arm-smmu.c:6437-6441). */
        SyncGlobalTlb();
        /* Safe now: neither the TLB nor the walk cache can reference these L3 pages any more. */
        ReleaseMarkedL3();
    }

    if (shape == kWhole) {
        m->used = false;
        m->scatter = false;
        if (map_count_ > 0u) {
            --map_count_;
        }
    } else if (shape == kHead) {
        /* A partial cut only shifts the *record*; the actual PAs live in the leaves and are
         * cleared per page above. m->pa is a diagnostic for a scatter mapping (page_pas[0]), so a
         * shifted value there is meaningless but harmless - nothing programs PTEs from it. */
        m->iova += bytes;
        m->pa += bytes;
        m->pages -= pages;
    } else {
        m->pages -= pages;
    }
    return kOk;
}

/* -------------------------------------------------------------------------------- TEARDOWN --- */
void Iris2Smmu::Teardown()
{
    if (!ops_) {
        ready_ = false;
        return;
    }
    /* 1. Stop translating immediately so nothing walks the tables we are about to free. */
    if (bank_ >= 0) {
        const UINT64 cb = UINT64(cb_base_off_) + UINT64(UINT32(bank_)) * UINT64(kPageSize);
        Write32Raw(cb + kCbSctlr, 0u);
    }
    /* 2. Reverse-order restore of every register this instance wrote. Because the write order
     * ended with SMR (which carries VALID) the reverse starts by removing the stream mapping. */
    for (UINT32 i = journal_count_; i > 0u; --i) {
        const Journal &j = journal_[i - 1u];
        if (j.width == 8u) {
            ops_->write64(ops_->ctx, j.off, j.old);
        } else {
            ops_->write32(ops_->ctx, j.off, UINT32(j.old));
        }
    }
    journal_count_ = 0;
    /* 3. Invalidate whatever the walker cached for our bank, then release the tables. */
    SyncTlb();
    SyncGlobalTlb();
    FreeTables();
    ready_ = false;
    bank_ = -1;
    smr_ = -1;
    map_count_ = 0;
    cursor_ = kIovaBase;
    ops_ = nullptr;
}

}  // namespace dagu_video

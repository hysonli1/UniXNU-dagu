// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2Smmu.cpp - IRIS2 (venus_ns) Apps SMMU domain & 32-bit IOVA window over package/_Qcom/smmu.
 *
 * All Apps SMMU MMIO, locking, SMR/CB ownership, CB programming, fault diagnostics, teardown
 * restore, and strictly per-bank localized TLBI (D1-1, D1-3, D1-5) are delegated to
 * dagu_qcom::QcomAppsSmmu. All 4 KiB 3-level LPAE Stage-1 page-table formatting, mapping,
 * scatter-gather, and deferred post-TLBI empty-L3 reclamation are delegated to
 * dagu_qcom::IoSmmuPgtable.
 */
#include "Iris2Smmu.h"

#ifndef DAGU_VIDEO_HOST_TEST
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOLib.h>
#endif

namespace dagu_video {
namespace {

constexpr UINT32 kPageSize = UINT32(dagu_qcom::kPageBytes);
constexpr UINT64 kAbove4G = 0x100000000ull;

UINT32 SmmuAlignUp(UINT32 v, UINT32 a)
{
    return (v + (a - 1u)) & ~(a - 1u);
}

INT32 MapQcomStatus(dagu_qcom::QcomSmmuStatus st)
{
    switch (st) {
    case dagu_qcom::QcomSmmuStatus::Ok:
        return Iris2Smmu::kOk;
    case dagu_qcom::QcomSmmuStatus::Argument:
    case dagu_qcom::QcomSmmuStatus::InvalidHandle:
    case dagu_qcom::QcomSmmuStatus::NotFound:
        return Iris2Smmu::kErrArgument;
    case dagu_qcom::QcomSmmuStatus::NoWindow:
        return Iris2Smmu::kErrNotInitialised;
    case dagu_qcom::QcomSmmuStatus::UnsupportedGeom:
    case dagu_qcom::QcomSmmuStatus::ClientPd:
    case dagu_qcom::QcomSmmuStatus::CacheLock:
    case dagu_qcom::QcomSmmuStatus::ReadbackMismatch:
        return Iris2Smmu::kErrGeometry;
    case dagu_qcom::QcomSmmuStatus::AddressWidth:
        return Iris2Smmu::kErrAbove4G;
    case dagu_qcom::QcomSmmuStatus::StreamConflict:
    case dagu_qcom::QcomSmmuStatus::ImmutableProtected:
        return Iris2Smmu::kErrStreamInUse;
    case dagu_qcom::QcomSmmuStatus::NoFreeSmr:
        return Iris2Smmu::kErrNoSmr;
    case dagu_qcom::QcomSmmuStatus::NoFreeBank:
    case dagu_qcom::QcomSmmuStatus::BusyBank:
        return Iris2Smmu::kErrNoBank;
    case dagu_qcom::QcomSmmuStatus::TlbSyncTimeout:
        return Iris2Smmu::kErrTlbSync;
    default:
        return Iris2Smmu::kErrGeometry;
    }
}

INT32 MapPgtableStatus(dagu_qcom::IoSmmuStatus st)
{
    switch (st) {
    case dagu_qcom::IoSmmuStatus::Ok:
        return Iris2Smmu::kOk;
    case dagu_qcom::IoSmmuStatus::Argument:
    case dagu_qcom::IoSmmuStatus::PoolOverlap:
    case dagu_qcom::IoSmmuStatus::SharedProtected:
        return Iris2Smmu::kErrArgument;
    case dagu_qcom::IoSmmuStatus::NotAllocated:
        return Iris2Smmu::kErrNotInitialised;
    case dagu_qcom::IoSmmuStatus::BadAlignment:
        return Iris2Smmu::kErrUnaligned;
    case dagu_qcom::IoSmmuStatus::AddressRange:
    case dagu_qcom::IoSmmuStatus::OutputRange:
        return Iris2Smmu::kErrIovaExhausted;
    case dagu_qcom::IoSmmuStatus::OutOfMemory:
    case dagu_qcom::IoSmmuStatus::SlotFull:
    case dagu_qcom::IoSmmuStatus::Poisoned:
    default:
        return Iris2Smmu::kErrTableFull;
    }
}

#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
UINT32 HostSmmuRd32(VOID *ctx, UINT32 offset)
{
    const Iris2Smmu::SmmuOps *ops = static_cast<const Iris2Smmu::SmmuOps *>(ctx);
    return ops->read32(ops->ctx, UINT64(offset));
}

VOID HostSmmuWr32(VOID *ctx, UINT32 offset, UINT32 value)
{
    const Iris2Smmu::SmmuOps *ops = static_cast<const Iris2Smmu::SmmuOps *>(ctx);
    ops->write32(ops->ctx, UINT64(offset), value);
}

UINT64 HostSmmuRd64(VOID *ctx, UINT32 offset)
{
    const Iris2Smmu::SmmuOps *ops = static_cast<const Iris2Smmu::SmmuOps *>(ctx);
    return ops->read64(ops->ctx, UINT64(offset));
}

VOID HostSmmuWr64(VOID *ctx, UINT32 offset, UINT64 value)
{
    const Iris2Smmu::SmmuOps *ops = static_cast<const Iris2Smmu::SmmuOps *>(ctx);
    ops->write64(ops->ctx, UINT64(offset), value);
}
#endif

#ifndef DAGU_VIDEO_HOST_TEST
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

void *SmmuAllocPageKernel(void *, UINT64 *out_pa)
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

void SmmuFreePageKernel(void *, void *va, UINT64)
{
    if (va) {
        IOFreeContiguous(va, kPageSize);
    }
}

void SmmuCacheCleanKernel(void *, void *va, UINT32 len)
{
    if (va && len) {
        SmmuCacheCleanVa(va, len);
    }
}

/* Kernel page-table memory callbacks only; all SMMU register I/O goes through QcomAppsSmmu. */
constexpr Iris2Smmu::SmmuOps kSmmuKernelPageOps = {
    nullptr, nullptr, nullptr, nullptr,
    &SmmuAllocPageKernel, &SmmuFreePageKernel, &SmmuCacheCleanKernel, nullptr};
#endif  // !DAGU_VIDEO_HOST_TEST

}  // namespace

/* ------------------------------------------------------------------------ PAGE-TABLE HOOKS --- */
UINT64 *Iris2Smmu::PgAllocPage(VOID *ctx, UINT64 *out_pa)
{
    Iris2Smmu *self = static_cast<Iris2Smmu *>(ctx);
    if (!self || !self->ops_ || !self->ops_->alloc_page || !out_pa) {
        return nullptr;
    }
    return static_cast<UINT64 *>(self->ops_->alloc_page(self->ops_->ctx, out_pa));
}

VOID Iris2Smmu::PgFreePage(VOID *ctx, UINT64 *va, UINT64 pa)
{
    Iris2Smmu *self = static_cast<Iris2Smmu *>(ctx);
    if (!self || !self->ops_ || !self->ops_->free_page || !va) {
        return;
    }
    self->ops_->free_page(self->ops_->ctx, va, pa);
}

VOID Iris2Smmu::PgCleanDcache(VOID *ctx, VOID *va, BYTES bytes)
{
    Iris2Smmu *self = static_cast<Iris2Smmu *>(ctx);
    if (!self || !self->ops_ || !self->ops_->cache_clean || !va || bytes == 0u) {
        return;
    }
    self->ops_->cache_clean(self->ops_->ctx, va, UINT32(bytes));
}

/* ---------------------------------------------------------------------------- HELPERS / TLB --- */
bool Iris2Smmu::Valid() const
{
    if (!ready_ || !ops_ || !ops_->alloc_page || !ops_->free_page || !ops_->cache_clean) {
        return false;
    }
    return bypass_ ? (bypass_handle_.active != FALSE) : (translate_handle_.active != FALSE);
}

/* Strictly per-bank localized TLBI (D1-3): QcomAppsSmmu::InvalidateDomainTlb issues
 * CB_S1_TLBIASID(asid) + CB_S1_TLBIALL(0) + CB_TLBSYNC(0) + poll CB_TLBSTATUS, never touching
 * global GR0_TLBIALLNSNH. A lost sync is recorded, not fatal. */
void Iris2Smmu::InvalidateTlb()
{
    if (bypass_ || !translate_handle_.active) {
        return;
    }
    if (dagu_qcom::QcomAppsSmmu::InvalidateDomainTlb(translate_handle_) ==
        dagu_qcom::QcomSmmuStatus::TlbSyncTimeout) {
        tlb_lost_ = true;
    }
}

/* Snapshot everything that can explain an SMMU fault via QcomAppsSmmu (read-only). */
BOOL Iris2Smmu::ReadFaultDiag(FaultDiag *out)
{
    if (!out) {
        return false;
    }
    *out = FaultDiag{};
    if (!Valid() || bank_ < 0 || smr_ < 0) {
        return false;
    }
    if (!bypass_) {
        dagu_qcom::QcomSmmuFaultDiag qd{};
        if (dagu_qcom::QcomAppsSmmu::ReadFaultDiag(translate_handle_, &qd) !=
            dagu_qcom::QcomSmmuStatus::Ok) {
            return false;
        }
        out->cb_fsr = qd.cbFsr;
        out->cb_far = qd.cbFar;
        out->cb_fsynr0 = qd.cbFsynr0;
        out->cb_sctlr = qd.cbSctlr;
        out->cb_actlr = qd.cbActlr;
        out->gr0_gfsr = qd.gr0Gfsr;
        out->gr0_gfsynr0 = qd.gr0Gfsynr0;
        out->gr0_gfsynr1 = qd.gr0Gfsynr1;
        out->gr0_gfsynr2 = qd.gr0Gfsynr2;
        out->smr_val = qd.smrVal;
        out->s2cr_val = qd.s2crVal;
        return true;
    }

    const UINT32 cb_off = cb_base_off_ + UINT32(bank_) * kPageSize;
    UINT32 far_lo = 0u;
    UINT32 far_hi = 0u;
    (void)dagu_qcom::QcomAppsSmmu::ReadReg32(cb_off + dagu_qcom::kSmmuCbFsr, &out->cb_fsr);
    (void)dagu_qcom::QcomAppsSmmu::ReadReg32(cb_off + dagu_qcom::kSmmuCbFar, &far_lo);
    (void)dagu_qcom::QcomAppsSmmu::ReadReg32(cb_off + dagu_qcom::kSmmuCbFar + 4u, &far_hi);
    out->cb_far = (UINT64(far_hi) << 32) | UINT64(far_lo);
    (void)dagu_qcom::QcomAppsSmmu::ReadReg32(cb_off + dagu_qcom::kSmmuCbFsynr0, &out->cb_fsynr0);
    (void)dagu_qcom::QcomAppsSmmu::ReadReg32(cb_off + dagu_qcom::kSmmuCbSctlr, &out->cb_sctlr);
    (void)dagu_qcom::QcomAppsSmmu::ReadReg32(cb_off + dagu_qcom::kSmmuCbActlr, &out->cb_actlr);
    (void)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegGfsr, &out->gr0_gfsr);
    (void)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegGfsynr0, &out->gr0_gfsynr0);
    (void)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegGfsynr1, &out->gr0_gfsynr1);
    (void)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::kSmmuRegGfsynr2, &out->gr0_gfsynr2);
    (void)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::SmmuSmrOff(UINT32(smr_)), &out->smr_val);
    (void)dagu_qcom::QcomAppsSmmu::ReadReg32(dagu_qcom::SmmuS2crOff(UINT32(smr_)), &out->s2cr_val);
    return true;
}

/* ------------------------------------------------------------------------------------ INIT --- */
bool Iris2Smmu::Init(bool bypass_mode, const SmmuOps *ops)
{
    if (pt_.IsAllocated()) {
        pt_.Free();
    }
    ready_ = false;
    bypass_ = bypass_mode;
    host_io_bound_ = false;
    num_smr_ = 0u;
    num_cb_ = 0u;
    cb_base_off_ = 0u;
    bank_ = -1;
    smr_ = -1;
    ops_ = nullptr;
    tlb_lost_ = false;
    init_error_ = kOk;
    map_count_ = 0u;
    cursor_ = kIovaBase;
    translate_handle_ = dagu_qcom::QcomSmmuTranslateHandle{};
    bypass_handle_ = dagu_qcom::QcomSmmuBypassHandle{};
    /* Reset mapping records here (also handles zero-initialized .bss instances in Iris2Device). */
    for (UINT32 i = 0; i < kMaxMappings; ++i) {
        maps_[i] = Mapping{0u, 0u, 0u, false, false};
    }

    if (ops) {
#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
        if (!ops->read32 || !ops->write32 || !ops->read64 || !ops->write64 ||
            !ops->alloc_page || !ops->free_page || !ops->cache_clean) {
            init_error_ = kErrArgument;
            return false;
        }
#else
        if (!ops->alloc_page || !ops->free_page || !ops->cache_clean) {
            init_error_ = kErrArgument;
            return false;
        }
#endif
        ops_ = ops;
    } else {
#ifndef DAGU_VIDEO_HOST_TEST
        ops_ = &kSmmuKernelPageOps;
#else
        init_error_ = kErrArgument;
        return false; /* host builds must inject SmmuOps */
#endif
    }

    auto fail_init = [&](INT32 err) -> bool {
        pt_.Free();
#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
        if (host_io_bound_) {
            dagu_qcom::QcomAppsSmmu::ResetForTest();
            host_io_bound_ = false;
        }
#endif
        init_error_ = err;
        ops_ = nullptr;
        bank_ = -1;
        smr_ = -1;
        ready_ = false;
        return false;
    };

#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
    if (ops) {
        dagu_qcom::QcomAppsSmmu::ResetForTest();
        dagu_qcom::QcomAppsSmmuIo io{};
        io.ctx = const_cast<void *>(static_cast<const void *>(ops_));
        io.rd32 = &HostSmmuRd32;
        io.wr32 = &HostSmmuWr32;
        io.rd64 = &HostSmmuRd64;
        io.wr64 = &HostSmmuWr64;
        const dagu_qcom::QcomSmmuStatus bind_st = dagu_qcom::QcomAppsSmmu::BindHostIo(&io);
        if (bind_st != dagu_qcom::QcomSmmuStatus::Ok) {
            return fail_init(MapQcomStatus(bind_st));
        }
        host_io_bound_ = true;
    }
#endif

    dagu_qcom::QcomSmmuGeometry geom{};
    const dagu_qcom::QcomSmmuStatus geom_st = dagu_qcom::QcomAppsSmmu::GetGeometry(&geom);
    if (geom_st != dagu_qcom::QcomSmmuStatus::Ok) {
        return fail_init(MapQcomStatus(geom_st));
    }
    if ((geom.idr0 & kIdr0Exids) != 0u) {
        return fail_init(kErrGeometry);
    }
    num_smr_ = geom.numSmr;
    num_cb_ = geom.numCb;
    cb_base_off_ = geom.cbBaseOff;

    if (bypass_) {
        dagu_qcom::QcomSmmuBypassReq req{};
        req.owner = dagu_qcom::QcomSmmuOwner::Video;
        req.streamId = static_cast<UINT16>(kSidVenusNs);
        req.streamMask = static_cast<UINT16>(kSidMask);
        req.s2crShcfg = dagu_qcom::kSmmuS2crShcfgNsh;
        req.keepIfTranslating = FALSE;
        req.allowReleaseFirmwareExact = FALSE;
        req.preferHighSmr = FALSE;
        req.clearCacheLockIfSet = TRUE;

        const dagu_qcom::QcomSmmuStatus st =
            dagu_qcom::QcomAppsSmmu::AttachBypass(req, &bypass_handle_);
        if (st != dagu_qcom::QcomSmmuStatus::Ok) {
            return fail_init(MapQcomStatus(st));
        }
        smr_ = INT32(bypass_handle_.slot);
        bank_ = INT32(bypass_handle_.bank);
        ready_ = true;
        return true;
    }

    /* Configure and allocate the 32-bit IA / 36-bit OA Stage-1 4K LPAE root page table. */
    dagu_qcom::IoSmmuPageOps pg_ops{};
    pg_ops.ctx = this;
    pg_ops.allocPage = &Iris2Smmu::PgAllocPage;
    pg_ops.freePage = &Iris2Smmu::PgFreePage;
    pg_ops.cleanDcache = &Iris2Smmu::PgCleanDcache;
    pg_ops.barrier = nullptr;
    pg_ops.allocMeta = nullptr;
    pg_ops.freeMeta = nullptr;

    if (pt_.Configure(pg_ops, 32u, 36u, kMaxL2, kMaxL3) != dagu_qcom::IoSmmuStatus::Ok ||
        pt_.SetSlotStorage(l2_slots_, kMaxL2, l3_slots_, kMaxL3) != dagu_qcom::IoSmmuStatus::Ok) {
        return fail_init(kErrArgument);
    }
    pt_.SetLargePages(FALSE);
    pt_.SetReclaimEmptyL3(TRUE);
    if (pt_.Alloc() != dagu_qcom::IoSmmuStatus::Ok) {
        return fail_init(kErrNoMemory);
    }

    /* Delegate SMR/CB allocation, CB programming (ACTLR = 0x103), readback verification,
     * stream exposure (S2CR-before-SMR), and per-bank localized TLBI to QcomAppsSmmu. */
    dagu_qcom::QcomSmmuTranslateReq req{};
    req.owner = dagu_qcom::QcomSmmuOwner::Video;
    req.streamId = static_cast<UINT16>(kSidVenusNs);
    req.streamMask = static_cast<UINT16>(kSidMask);
    req.rootPa = pt_.RootPa();
    req.asid = 0u; /* auto-assign unique per-bank ASID = bank */
    req.cbar = dagu_qcom::IoSmmuCbFormat::kCbarStage1Bypass;   /* 0x0001F300 */
    req.cba2r = dagu_qcom::IoSmmuCbFormat::kCba2rVa64;         /* 0x00000001 */
    req.ttbcr2 = dagu_qcom::IoSmmuCbFormat::kTtbcr2Asid16Ps36; /* 0x00038011 */
    req.ttbcr = dagu_qcom::IoSmmuCbFormat::kTtbcrVa32;         /* 0x80802020 */
    req.mair0 = dagu_qcom::IoSmmuCbFormat::kMair0Default;      /* 0x0000FF44 */
    req.mair1 = dagu_qcom::IoSmmuCbFormat::kMair1Default;      /* 0x00000000 */
    req.sctlr = dagu_qcom::IoSmmuCbFormat::kSctlrStage1Enable; /* 0x00001167 */
    req.writeActlr = TRUE;
    req.actlr = kActlrVenus;                                   /* 0x00000103 */
    req.s2crShcfg = dagu_qcom::kSmmuS2crShcfgNsh;              /* 3 = NSH */
    req.tlbPollTries = kTlbPollTries;
    req.clearActlrCpreAfterEnable = FALSE;
    req.adoptExistingIfNonTranslating = FALSE;
    req.preferHighSmr = FALSE;
    req.preferHighBank = TRUE;
    req.clearCacheLockIfSet = TRUE;

    const dagu_qcom::QcomSmmuStatus dom_st =
        dagu_qcom::QcomAppsSmmu::CreateTranslateDomain(req, &translate_handle_);
    if (dom_st != dagu_qcom::QcomSmmuStatus::Ok) {
        if (dom_st == dagu_qcom::QcomSmmuStatus::TlbSyncTimeout) {
            tlb_lost_ = true;
        }
        return fail_init(MapQcomStatus(dom_st));
    }

    smr_ = INT32(translate_handle_.slot);
    bank_ = INT32(translate_handle_.bank);
    ready_ = true;
    return true;
}

/* -------------------------------------------------------------------------- IOVA ALLOCATOR --- */
/* First-fit allocation over [kIovaBase, kIovaLimit) driven by the live mapping records. */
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
        return kErrArgument;
    }
    const UINT64 limit = UINT64(kIovaLimit);
    const UINT64 align64 = UINT64(a);
    const UINT64 bytes64 = UINT64(bytes);
    if (bytes64 > limit - UINT64(kIovaBase)) {
        return kErrIovaExhausted;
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
            cursor_ = UINT32(cand + bytes64);
            return kOk;
        }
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

    if (map_count_ >= kMaxMappings) {
        return kErrTableFull;
    }

    UINT32 iova = 0;
    const int ast = AllocIova(bytes, kPageSize, &iova);
    if (ast != kOk) {
        return ast;
    }

    const dagu_qcom::IoSmmuStatus st = pt_.Map(UINT64(iova), pa, BYTES(bytes), kLeafUnpriv);
    if (st != dagu_qcom::IoSmmuStatus::Ok) {
        return MapPgtableStatus(st);
    }
    if (!AddMapping(iova, pa, pages)) {
        (void)pt_.Unmap(UINT64(iova), BYTES(bytes));
        InvalidateTlb();
        (void)pt_.DrainRetiredL3();
        return kErrTableFull;
    }
    InvalidateTlb();
    *out_iova = iova;
    return kOk;
}

int Iris2Smmu::MapScatter(const UINT64 *page_pas, UINT32 page_count, UINT32 *out_iova)
{
    if (!Valid()) {
        return kErrNotInitialised;
    }
    if (!page_pas || page_count == 0u || !out_iova) {
        return kErrArgument;
    }
    if (bypass_) {
        return kErrArgument;
    }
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
    if (map_count_ >= kMaxMappings) {
        return kErrTableFull;
    }

    UINT32 iova = 0;
    const int ast = AllocIova(UINT32(bytes64), kPageSize, &iova);
    if (ast != kOk) {
        return ast;
    }

    const dagu_qcom::IoSmmuStatus st =
        pt_.MapScatter(UINT64(iova), page_pas, page_count, kLeafUnpriv);
    if (st != dagu_qcom::IoSmmuStatus::Ok) {
        return MapPgtableStatus(st);
    }
    if (!AddMapping(iova, page_pas[0], page_count, true)) {
        (void)pt_.Unmap(UINT64(iova), BYTES(bytes64));
        InvalidateTlb();
        (void)pt_.DrainRetiredL3();
        return kErrTableFull;
    }
    InvalidateTlb();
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
        /* Unmap in chunks bounded below IoSmmuPgtable::kRetiredMax (32) L3 windows so every
         * emptied L3 table is unlinked, locally TLB-invalidated, and reclaimed after TLBSYNC. */
        constexpr UINT32 kMaxUnmapChunk = 30u * UINT32(dagu_qcom::kBlockBytes);
        UINT32 off = 0u;
        while (off < bytes) {
            const UINT32 chunk =
                ((bytes - off) > kMaxUnmapChunk) ? kMaxUnmapChunk : (bytes - off);
            const dagu_qcom::IoSmmuStatus st = pt_.Unmap(UINT64(iova) + UINT64(off), BYTES(chunk));
            if (st != dagu_qcom::IoSmmuStatus::Ok) {
                InvalidateTlb();
                (void)pt_.DrainRetiredL3();
                return MapPgtableStatus(st);
            }
            /* Strict ordering (v152 + D1-3):
             *   1. pt_.Unmap() cleared leaves, unlinked emptied L3s from L2, cleaned & barriered;
             *   2. InvalidateTlb() issues localized CB_S1_TLBIASID + CB_S1_TLBIALL + CB_TLBSYNC;
             *   3. pt_.DrainRetiredL3() frees the retired L3 pages only after CB_TLBSTATUS drains. */
            InvalidateTlb();
            (void)pt_.DrainRetiredL3();
            off += chunk;
        }
    }

    if (shape == kWhole) {
        m->used = false;
        m->scatter = false;
        if (map_count_ > 0u) {
            --map_count_;
        }
    } else if (shape == kHead) {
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
    /* 1. Detach stream, disable translation, restore prior CB/SMR/S2CR image, and run localized
     *    TLBI via QcomAppsSmmu BEFORE returning any page-table pages to the allocator. */
    if (bypass_) {
        if (bypass_handle_.active) {
            (void)dagu_qcom::QcomAppsSmmu::DetachBypass(&bypass_handle_);
        }
    } else {
        if (translate_handle_.active) {
            (void)dagu_qcom::QcomAppsSmmu::DestroyTranslateDomain(&translate_handle_);
        }
    }
    /* 2. Free all page tables (root, L2, L3, and any pending retired L3s). */
    pt_.Free();

#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
    if (host_io_bound_) {
        dagu_qcom::QcomAppsSmmu::ResetForTest();
        host_io_bound_ = false;
    }
#endif

    ready_ = false;
    bypass_ = false;
    bank_ = -1;
    smr_ = -1;
    map_count_ = 0u;
    for (UINT32 i = 0; i < kMaxMappings; ++i) {
        maps_[i] = Mapping{0u, 0u, 0u, false, false};
    }
    cursor_ = kIovaBase;
    ops_ = nullptr;
}

}  // namespace dagu_video

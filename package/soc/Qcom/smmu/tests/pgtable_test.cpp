/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host unit tests for package/soc/Qcom/smmu/IoSmmuPgtable.{h,cpp}:
 *   1. ARMv8 4K 3-level LPAE format, index math, descriptor builders/decoders, SM8250 CB profile
 *   2. 4K page map/unmap, overwroteValid, D-cache clean callbacks, zero-heap inline & external slots
 *   3. MapScatter (non-contiguous pages) + pre-validation atomicity
 *   4. 2 MiB L2 block fast path, remap overwrite, partial unmap/map split, whole-block unmap
 *   5. Deferred empty-L3 reclamation (unlink -> post-TLBI DrainRetiredL3) + queue cap
 *   6. Shared L1 subtree (EnsureL2 / BindSharedL1 / HasSharedL1) + 512-entry UBSan safety
 *   7. Table-pool physical range guard (SetPoolRange / AddPoolRange + owned table self-map block)
 *   8. Failure poisoning (poisoned_): clean Pass-1 OOM rollback AND automatic/forced poisoning
 *   9. Read-budgeted physical graph auditor (IoSmmuAudit): cycles (l1[0]=self, L2->L1, L2->self),
 *      duplicate tables, leaf aliasing pool/tables, OA overflow, bad alignment, illegal L3 0b01 /
 *      L1 block / out-of-IA entries, read budget exhaustion, I/O error, explicit scratch.
 */
#include "IoSmmuPgtable.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace dagu_qcom;

namespace {

INT32 gChecks = 0;
INT32 gFailures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++gChecks;                                                      \
        if (!(cond)) {                                                  \
            ++gFailures;                                                \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

#define CHECK_EQ(got, want)                                                                    \
    do {                                                                                       \
        ++gChecks;                                                                             \
        const UINT64 _g = (UINT64)(got);                                                       \
        const UINT64 _w = (UINT64)(want);                                                      \
        if (_g != _w) {                                                                        \
            ++gFailures;                                                                       \
            std::printf("FAIL %s:%d: %s got 0x%llx (%llu) want 0x%llx (%llu)\n", __FILE__,     \
                        __LINE__, #got, (unsigned long long)_g, (unsigned long long)_g,        \
                        (unsigned long long)_w, (unsigned long long)_w);                       \
        }                                                                                      \
    } while (0)

#define CHECK_STATUS(got, want)                                                               \
    do {                                                                                      \
        ++gChecks;                                                                            \
        const IoSmmuStatus _g = (got);                                                        \
        const IoSmmuStatus _w = (want);                                                       \
        if (_g != _w) {                                                                       \
            ++gFailures;                                                                      \
            std::printf("FAIL %s:%d: %s got %s (%d) want %s (%d)\n", __FILE__, __LINE__,      \
                        #got, IoSmmuStatusName(_g), (int)_g, IoSmmuStatusName(_w), (int)_w);  \
        }                                                                                     \
    } while (0)

#define SECTION(name) std::printf("== %s\n", name)

/* ============================================================================================
 * Fake Physical Page-Table Pool (4 KiB pages backed by a flat host array)
 * ============================================================================================ */
struct FakePtRam {
    static constexpr UINT32 kMaxPages = 128u;
    static constexpr UINT64 kPoolBasePa = 0x0000000090000000ull; /* 36-bit safe physical base */

    alignas(4096) UINT64 pages[kMaxPages][kEntriesPerTable]{};
    BOOL used[kMaxPages]{};
    UINT32 limitPages = kMaxPages;
    UINT32 livePages = 0u;
    UINT32 allocCalls = 0u;
    UINT32 freeCalls = 0u;
    UINT32 cleanCalls = 0u;
    UINT64 cleanBytes = 0ull;
    UINT32 barrierCalls = 0u;
    UINT32 metaLive = 0u;
    BOOL failNextRead = FALSE;

    VOID Reset(UINT32 cap = kMaxPages)
    {
        std::memset(pages, 0, sizeof(pages));
        for (UINT32 i = 0; i < kMaxPages; ++i) used[i] = FALSE;
        limitPages = cap <= kMaxPages ? cap : kMaxPages;
        livePages = 0u;
        allocCalls = 0u;
        freeCalls = 0u;
        cleanCalls = 0u;
        cleanBytes = 0ull;
        barrierCalls = 0u;
        metaLive = 0u;
        failNextRead = FALSE;
    }

    UINT64 PoolBytes() const { return (UINT64)kMaxPages * kPageBytes; }
    UINT64 PagePa(UINT32 idx) const { return kPoolBasePa + (UINT64)idx * kPageBytes; }

    static UINT64 *AllocPage(VOID *ctx, UINT64 *outPa)
    {
        FakePtRam *const r = static_cast<FakePtRam *>(ctx);
        ++r->allocCalls;
        for (UINT32 i = 0; i < r->limitPages; ++i) {
            if (!r->used[i]) {
                r->used[i] = TRUE;
                ++r->livePages;
                /* Fill with non-zero poison pattern to prove IoSmmuPgtable zeroes new pages! */
                for (UINT32 j = 0; j < kEntriesPerTable; ++j) r->pages[i][j] = 0xDEADBEEFDEADBEEFull;
                *outPa = r->PagePa(i);
                return r->pages[i];
            }
        }
        return nullptr;
    }

    static VOID FreePage(VOID *ctx, UINT64 *va, UINT64 pa)
    {
        FakePtRam *const r = static_cast<FakePtRam *>(ctx);
        (VOID)va;
        if (pa < kPoolBasePa || pa >= kPoolBasePa + r->PoolBytes()) return;
        const UINT32 idx = (UINT32)((pa - kPoolBasePa) / kPageBytes);
        if (idx < kMaxPages && r->used[idx]) {
            r->used[idx] = FALSE;
            --r->livePages;
            ++r->freeCalls;
        }
    }

    static VOID CleanDcache(VOID *ctx, VOID *va, BYTES bytes)
    {
        FakePtRam *const r = static_cast<FakePtRam *>(ctx);
        (VOID)va;
        ++r->cleanCalls;
        r->cleanBytes += (UINT64)bytes;
    }

    static VOID Barrier(VOID *ctx)
    {
        FakePtRam *const r = static_cast<FakePtRam *>(ctx);
        ++r->barrierCalls;
    }

    static VOID *AllocMeta(VOID *ctx, BYTES bytes)
    {
        FakePtRam *const r = static_cast<FakePtRam *>(ctx);
        VOID *p = std::malloc(bytes);
        if (p) ++r->metaLive;
        return p;
    }

    static VOID FreeMeta(VOID *ctx, VOID *p, BYTES bytes)
    {
        FakePtRam *const r = static_cast<FakePtRam *>(ctx);
        (VOID)bytes;
        if (p) {
            --r->metaLive;
            std::free(p);
        }
    }

    static BOOL ReadPage(VOID *ctx, UINT64 pa, UINT64 *outEntries512)
    {
        FakePtRam *const r = static_cast<FakePtRam *>(ctx);
        if (r->failNextRead) {
            r->failNextRead = FALSE;
            return FALSE;
        }
        if (pa < kPoolBasePa || pa >= kPoolBasePa + r->PoolBytes() || (pa & kPageMask) != 0ull) {
            return FALSE;
        }
        const UINT32 idx = (UINT32)((pa - kPoolBasePa) / kPageBytes);
        std::memcpy(outEntries512, r->pages[idx], (BYTES)kPageBytes);
        return TRUE;
    }

    IoSmmuPageOps Ops(BOOL withMeta = TRUE, BOOL withFree = TRUE)
    {
        IoSmmuPageOps ops{};
        ops.ctx = this;
        ops.allocPage = &FakePtRam::AllocPage;
        ops.freePage = withFree ? &FakePtRam::FreePage : nullptr;
        ops.cleanDcache = &FakePtRam::CleanDcache;
        ops.barrier = &FakePtRam::Barrier;
        ops.allocMeta = withMeta ? &FakePtRam::AllocMeta : nullptr;
        ops.freeMeta = withMeta ? &FakePtRam::FreeMeta : nullptr;
        return ops;
    }
};

/* ============================================================================================
 * 1. Format, Index Math, Descriptor Primitives & Canonical SM8250 CB Profile
 * ============================================================================================ */
VOID TestFormatAndProfiles()
{
    SECTION("1. Format, descriptor primitives & SM8250 CB profile");

    /* Geometry & index extraction */
    CHECK_EQ(kPageBytes, 4096ull);
    CHECK_EQ(kBlockBytes, 0x200000ull);
    CHECK_EQ(kEntriesPerTable, 512u);
    CHECK_EQ(kPaMask, 0x0000FFFFFFFFF000ull);
    CHECK_EQ(kBlockPaMask, 0x0000FFFFFFE00000ull);

    const UINT64 va = (3ull << 30) | (0x123ull << 21) | (0x1ABull << 12) | 0x456ull;
    CHECK_EQ(L1Index(va), 3u);
    CHECK_EQ(L2Index(va), 0x123u);
    CHECK_EQ(L3Index(va), 0x1ABu);
    CHECK_EQ(L2Key(va), (3u << 9) | 0x123u);

    CHECK_EQ(L1EntriesForInputBits(32u), 4u);
    CHECK_EQ(L1EntriesForInputBits(36u), 64u);
    CHECK_EQ(L1EntriesForInputBits(39u), 512u);
    CHECK_EQ(L1EntriesForInputBits(30u), 0u);
    CHECK_EQ(L1EntriesForInputBits(40u), 0u);

    /* Canonical leaf bit presets */
    CHECK_EQ(kLeafGpuUnpriv, 0xE43ull);
    CHECK_EQ(kLeafGpuPriv, 0xE03ull);
    CHECK_EQ(kLeafGpuUnprivWbInner, 0xF47ull);
    CHECK_EQ(LeafUnprivAttrs(0u, 2u), 0xE43ull);
    CHECK_EQ(LeafUnprivAttrs(1u, 3u), 0xF47ull);
    CHECK_EQ(LeafUnprivAttrs(1u, 2u), 0xE47ull);
    CHECK_EQ(kLeafGpuPrivNonExec, (3ull << 53) | 0xE03ull);
    CHECK_EQ(kLeafGpuUnprivNonExec, (3ull << 53) | 0xE43ull);
    CHECK_EQ(kLeafAppsNormalUnpriv, 0x743ull);
    CHECK_EQ(kLeafAppsNormalPriv, 0x703ull);
    CHECK_EQ(kLeafDpuUnprivNc, 0x443ull);
    CHECK_EQ(kLeafAppsDevicePrivNx, (3ull << 53) | 0x60Bull);

    /* Descriptor builders & decoders */
    const UINT64 td = MakeTableDesc(0x0000000123456000ull);
    CHECK_EQ(td, 0x0000000123456003ull);
    CHECK(IsValidDesc(td));
    CHECK(IsTableDesc(td));
    CHECK(!IsBlockDesc(td));
    CHECK_EQ(DescOutputPa(td), 0x0000000123456000ull);

    const UINT64 pd = MakePageLeafDesc(0x0000000240005000ull, kLeafGpuUnprivNonExec);
    CHECK_EQ(pd, 0x0060000240005E43ull);
    CHECK(IsValidDesc(pd));
    CHECK(IsPageDesc(pd));
    CHECK(!IsBlockDesc(pd));
    CHECK_EQ(DescOutputPa(pd), 0x0000000240005000ull);

    /* MakeBlock2MDesc clears bit 1 (0b11 -> 0b01) and masks PA to 2 MiB while preserving attrs */
    const UINT64 bd = MakeBlock2MDesc(0x0000000240200000ull, kLeafGpuUnprivNonExec);
    CHECK_EQ(bd, 0x0060000240200E41ull);
    CHECK(IsValidDesc(bd));
    CHECK(IsBlockDesc(bd));
    CHECK(!IsTableDesc(bd));
    CHECK(!IsPageDesc(bd));
    CHECK_EQ(DescOutputPa(bd), 0x0000000240200000ull);
    CHECK_EQ(BlockDescToPageAttrs(bd), kLeafGpuUnprivNonExec);

    /* Invalid encodings */
    CHECK(!IsValidDesc(0ull));
    CHECK(!IsValidDesc(2ull));
    CHECK_EQ(DescOutputPa(0ull), 0ull);
    CHECK_EQ(DescOutputPa(0x12345002ull), 0ull);

    /* Canonical SM8250 CB register profile */
    CHECK_EQ(IoSmmuCbFormat::kCbarBypass, 0x00010000u);
    CHECK_EQ(IoSmmuCbFormat::kCbarStage1Bypass, 0x0001F300u);
    CHECK_EQ(IoSmmuCbFormat::kCba2rVa64, 0x00000001u);
    CHECK_EQ(IoSmmuCbFormat::kTtbcr2Asid16Ps36, 0x00038011u);
    CHECK_EQ(IoSmmuCbFormat::MakeTtbcr2(IoSmmuCbFormat::kTtbcr2Pasize36, TRUE, 7u), 0x00038011u);
    CHECK_EQ(IoSmmuCbFormat::MakeTtbcr2(IoSmmuCbFormat::kTtbcr2Pasize48, FALSE, 7u), 0x00038005u);
    CHECK_EQ(IoSmmuCbFormat::kTtbcrVa32, 0x80802020u);
    CHECK_EQ(IoSmmuCbFormat::kTtbcrVa36, 0x8080201Cu);
    CHECK_EQ(IoSmmuCbFormat::kTtbcrVa39, 0x80802019u);
    CHECK_EQ(IoSmmuCbFormat::MakeTtbcr4k(32u), 0x80802020u);
    CHECK_EQ(IoSmmuCbFormat::MakeTtbcr4k(36u), 0x8080201Cu);
    CHECK_EQ(IoSmmuCbFormat::MakeTtbcr4k(39u), 0x80802019u);
    CHECK_EQ(IoSmmuCbFormat::kMair0Default, 0x0000FF44u);
    CHECK_EQ(IoSmmuCbFormat::kMair0Default & 0xFFu, IoSmmuCbFormat::kMairAttrNormalNc);
    CHECK_EQ((IoSmmuCbFormat::kMair0Default >> 8) & 0xFFu, IoSmmuCbFormat::kMairAttrNormalWbWa);
    CHECK_EQ(IoSmmuCbFormat::kSctlrStage1Enable, 0x00001167u);
    CHECK_EQ(IoSmmuCbFormat::kSctlrStage1Passthrough, 0x00001166u);
    CHECK_EQ(IoSmmuCbFormat::MakeTtbr0(0x0042u, 0x0000000123456000ull), 0x0042000123456000ull);
}

/* ============================================================================================
 * 2. 4K Map/Unmap, overwroteValid, D-cache Clean & Zero-Heap Slot Modes
 * ============================================================================================ */
VOID Test4KMapUnmapAndZeroHeap()
{
    SECTION("2. 4K map/unmap, overwroteValid, D-cache clean & zero-heap modes");

    FakePtRam ram;
    ram.Reset();
    IoSmmuPgtable pt;
    CHECK_STATUS(pt.Configure(ram.Ops(TRUE), 36u, 36u), IoSmmuStatus::Ok);
    CHECK_STATUS(pt.SetPoolRange(FakePtRam::kPoolBasePa, ram.PoolBytes()), IoSmmuStatus::Ok);

    /* Refusals before Alloc */
    CHECK_STATUS(pt.Map(0x80000000ull, 0x40000000ull, 0x1000u, kLeafGpuUnpriv),
                 IoSmmuStatus::NotAllocated);
    CHECK_STATUS(pt.Unmap(0x80000000ull, 0x1000u), IoSmmuStatus::NotAllocated);

    CHECK_STATUS(pt.Alloc(), IoSmmuStatus::Ok);
    CHECK_STATUS(pt.Alloc(), IoSmmuStatus::Ok); /* idempotent */
    CHECK_EQ(ram.livePages, 1u);
    CHECK(ram.cleanCalls >= 1u);

    /* Argument & range checks */
    CHECK_STATUS(pt.Map(0x80000100ull, 0x40000000ull, 0x1000u, kLeafGpuUnpriv),
                 IoSmmuStatus::Argument);
    CHECK_STATUS(pt.Map(0x80000000ull, 0x40000100ull, 0x1000u, kLeafGpuUnpriv),
                 IoSmmuStatus::Argument);
    CHECK_STATUS(pt.Map(0x80000000ull, 0x40000000ull, 0x0u, kLeafGpuUnpriv),
                 IoSmmuStatus::Argument);
    CHECK_STATUS(pt.Map(0x80000000ull, 0x40000000ull, 0x1001u, kLeafGpuUnpriv),
                 IoSmmuStatus::Argument);
    CHECK_STATUS(pt.Map(1ull << 36, 0x40000000ull, 0x1000u, kLeafGpuUnpriv),
                 IoSmmuStatus::AddressRange);
    CHECK_STATUS(pt.Map(0x80000000ull, 1ull << 36, 0x1000u, kLeafGpuUnpriv),
                 IoSmmuStatus::AddressRange);

    /* Map 4 pages straddling a 2 MiB boundary (0x801FE000 .. 0x80202000) */
    BOOL overwrote = TRUE;
    const UINT32 cleansBefore = ram.cleanCalls;
    CHECK_STATUS(pt.Map(0x801FE000ull, 0x40000000ull, 0x4000u, kLeafGpuUnpriv, &overwrote),
                 IoSmmuStatus::Ok);
    CHECK(!overwrote);
    CHECK(ram.cleanCalls > cleansBefore);
    CHECK_EQ(pt.L2Count(), 1u);
    CHECK_EQ(pt.L3Count(), 2u);
    CHECK_EQ(ram.livePages, 4u); /* root + 1 L2 + 2 L3 */

    for (UINT32 p = 0; p < 4u; ++p) {
        UINT64 l1 = 0, l2 = 0, l3 = 0;
        CHECK_STATUS(pt.Describe(0x801FE000ull + (UINT64)p * kPageBytes, &l1, &l2, &l3),
                     IoSmmuStatus::Ok);
        CHECK(IsTableDesc(l1) && IsTableDesc(l2) && IsPageDesc(l3));
        CHECK_EQ(l3, MakePageLeafDesc(0x40000000ull + (UINT64)p * kPageBytes, kLeafGpuUnpriv));
    }

    /* Remap overlapping range -> overwroteValid must be TRUE */
    CHECK_STATUS(pt.Map(0x801FF000ull, 0x50000000ull, 0x2000u, kLeafAppsNormalUnprivNx, &overwrote),
                 IoSmmuStatus::Ok);
    CHECK(overwrote);
    UINT64 dump[4]{};
    CHECK_STATUS(pt.DumpL3Range(0x801FE000ull, 510u, 2u, dump), IoSmmuStatus::Ok);
    CHECK_EQ(dump[0], MakePageLeafDesc(0x40000000ull, kLeafGpuUnpriv));
    CHECK_EQ(dump[1], MakePageLeafDesc(0x50000000ull, kLeafAppsNormalUnprivNx));

    /* Live self-audit passes with exact counts */
    IoSmmuAuditReport rep{};
    CHECK_STATUS(pt.Audit(&rep), IoSmmuStatus::Ok);
    CHECK_EQ(rep.tablesRead, 4u);
    CHECK_EQ(rep.l2Tables, 1u);
    CHECK_EQ(rep.l3Tables, 2u);
    CHECK_EQ(rep.pages4K, 4ull);
    CHECK_EQ(rep.blocks2M, 0ull);

    /* Unmap middle 2 pages and verify edges survive */
    CHECK_STATUS(pt.Unmap(0x801FF000ull, 0x2000u), IoSmmuStatus::Ok);
    UINT64 l1 = 0, l2 = 0, l3 = 0;
    CHECK_STATUS(pt.Describe(0x801FE000ull, &l1, &l2, &l3), IoSmmuStatus::Ok);
    CHECK_EQ(l3, MakePageLeafDesc(0x40000000ull, kLeafGpuUnpriv));
    CHECK_STATUS(pt.Describe(0x801FF000ull, &l1, &l2, &l3), IoSmmuStatus::Ok);
    CHECK_EQ(l3, 0ull);
    CHECK_STATUS(pt.Describe(0x80200000ull, &l1, &l2, &l3), IoSmmuStatus::Ok);
    CHECK_EQ(l3, 0ull);
    CHECK_STATUS(pt.Describe(0x80201000ull, &l1, &l2, &l3), IoSmmuStatus::Ok);
    CHECK_EQ(l3, MakePageLeafDesc(0x40003000ull, kLeafGpuUnpriv));

    pt.Free();
    CHECK_EQ(ram.livePages, 0u);
    CHECK_EQ(ram.metaLive, 0u);

    /* Zero-heap mode with external .bss-style slot arrays (like Iris2 / WiFi) */
    {
        FakePtRam zram;
        zram.Reset();
        IoSmmuSlot extL2[2]{};
        IoSmmuSlot extL3[3]{};
        IoSmmuPgtable zpt;
        CHECK_STATUS(zpt.Configure(zram.Ops(/*withMeta=*/FALSE), 36u, 36u, 2u, 3u),
                     IoSmmuStatus::Ok);
        CHECK_STATUS(zpt.SetSlotStorage(extL2, 2u, extL3, 3u), IoSmmuStatus::Ok);
        CHECK_STATUS(zpt.Alloc(), IoSmmuStatus::Ok);
        /* 3 L3s fit (6 MiB), 4th L3 (8 MiB) must hit SlotFull and roll back cleanly */
        CHECK_STATUS(zpt.Map(0x80000000ull, 0x20000000ull, 0x600000u, kLeafGpuUnpriv),
                     IoSmmuStatus::Ok);
        CHECK_EQ(zram.metaLive, 0u);
        const UINT32 beforeFail = zram.livePages;
        CHECK_STATUS(zpt.Map(0x80600000ull, 0x30000000ull, 0x200000u, kLeafGpuUnpriv),
                     IoSmmuStatus::SlotFull);
        CHECK_EQ(zram.livePages, beforeFail);
        CHECK(!zpt.IsPoisoned());
        zpt.Free();
        CHECK_EQ(zram.livePages, 0u);
    }
}

/* ============================================================================================
 * 3. MapScatter + Pre-Validation Atomicity
 * ============================================================================================ */
VOID TestMapScatter()
{
    SECTION("3. MapScatter (non-contiguous pages + pre-validation)");

    FakePtRam ram;
    ram.Reset();
    IoSmmuPgtable pt;
    CHECK_STATUS(pt.Configure(ram.Ops(TRUE), 36u, 36u), IoSmmuStatus::Ok);
    CHECK_STATUS(pt.SetPoolRange(FakePtRam::kPoolBasePa, ram.PoolBytes()), IoSmmuStatus::Ok);
    CHECK_STATUS(pt.Alloc(), IoSmmuStatus::Ok);

    constexpr UINT32 kPages = 515u; /* crosses a 2 MiB L3 boundary */
    UINT64 pas[kPages]{};
    for (UINT32 i = 0; i < kPages; ++i) {
        /* Deliberately non-contiguous descending/strided physical pages */
        pas[i] = 0x50000000ull + (UINT64)(kPages - i) * 0x3000ull;
    }

    /* Inject a bad page near the end: must fail BEFORE touching any table */
    pas[510] = 0x50000123ull; /* misaligned */
    CHECK_STATUS(pt.MapScatter(0xA0000000ull, pas, kPages, kLeafGpuUnpriv),
                 IoSmmuStatus::Argument);
    CHECK_EQ(ram.livePages, 1u);

    pas[510] = (1ull << 36); /* exceeds 36-bit outputBits */
    CHECK_STATUS(pt.MapScatter(0xA0000000ull, pas, kPages, kLeafGpuUnpriv),
                 IoSmmuStatus::AddressRange);
    CHECK_EQ(ram.livePages, 1u);

    pas[510] = FakePtRam::kPoolBasePa + 0x5000ull; /* overlaps table pool */
    CHECK_STATUS(pt.MapScatter(0xA0000000ull, pas, kPages, kLeafGpuUnpriv),
                 IoSmmuStatus::PoolOverlap);
    CHECK_EQ(ram.livePages, 1u);

    /* Restore valid PA and map all 515 scattered pages */
    pas[510] = 0x50000000ull + (UINT64)(kPages - 510u) * 0x3000ull;
    BOOL overwrote = TRUE;
    CHECK_STATUS(pt.MapScatter(0xA0000000ull, pas, kPages, kLeafGpuUnprivNonExec, &overwrote),
                 IoSmmuStatus::Ok);
    CHECK(!overwrote);
    CHECK_EQ(pt.L2Count(), 1u);
    CHECK_EQ(pt.L3Count(), 2u);

    BOOL allMatch = TRUE;
    for (UINT32 i = 0; i < kPages; ++i) {
        UINT64 l1 = 0, l2 = 0, l3 = 0;
        if (pt.Describe(0xA0000000ull + (UINT64)i * kPageBytes, &l1, &l2, &l3) !=
                IoSmmuStatus::Ok ||
            l3 != MakePageLeafDesc(pas[i], kLeafGpuUnprivNonExec)) {
            allMatch = FALSE;
        }
    }
    CHECK(allMatch);

    /* Remapping 1 overlapping page reports overwroteValid = TRUE */
    const UINT64 onePa = 0x60000000ull;
    CHECK_STATUS(pt.MapScatter(0xA0002000ull, &onePa, 1u, kLeafGpuUnpriv, &overwrote),
                 IoSmmuStatus::Ok);
    CHECK(overwrote);

    IoSmmuAuditReport rep{};
    CHECK_STATUS(pt.Audit(&rep), IoSmmuStatus::Ok);
    CHECK_EQ(rep.pages4K, (UINT64)kPages);

    pt.Free();
    CHECK_EQ(ram.livePages, 0u);
    CHECK_EQ(ram.metaLive, 0u);
}

/* ============================================================================================
 * 4. 2 MiB Block Fast Path + Split + Whole-Block Unmap
 * ============================================================================================ */
VOID TestLargePages2M()
{
    SECTION("4. 2 MiB block fast path, overwrite, partial split & whole-block unmap");

    FakePtRam ram;
    ram.Reset();
    IoSmmuPgtable pt;
    CHECK_STATUS(pt.Configure(ram.Ops(TRUE), 36u, 36u), IoSmmuStatus::Ok);
    CHECK_STATUS(pt.Alloc(), IoSmmuStatus::Ok);
    pt.SetLargePages(TRUE);
    CHECK(pt.LargePages());

    const UINT64 va = 0x80000000ull;
    const UINT64 pa = 0x40000000ull;
    BOOL overwrote = TRUE;
    CHECK_STATUS(pt.Map(va, pa, (BYTES)(4u * kBlockBytes), kLeafGpuUnprivNonExec, &overwrote),
                 IoSmmuStatus::Ok);
    CHECK(!overwrote);
    CHECK_EQ(pt.L2Count(), 1u);
    CHECK_EQ(pt.L3Count(), 0u);
    CHECK_EQ(ram.livePages, 2u); /* root + 1 L2 only! */
    CHECK_EQ(pt.LargeMapCount(), 4ull);

    /* Verify block descriptor preserves PXN/UXN and uses 0b01 */
    UINT64 l1 = 0, l2 = 0, l3 = 0;
    CHECK_STATUS(pt.Describe(va + 0x123000ull, &l1, &l2, &l3), IoSmmuStatus::Ok);
    CHECK(IsBlockDesc(l2));
    CHECK_EQ(l2, MakeBlock2MDesc(pa, kLeafGpuUnprivNonExec));
    CHECK_EQ(l3, l2);

    /* DumpL3Range synthesizes equivalent 4K leaves preserving upper PXN/UXN bits */
    UINT64 synth[3]{};
    CHECK_STATUS(pt.DumpL3Range(va, 5u, 3u, synth), IoSmmuStatus::Ok);
    CHECK_EQ(synth[0], MakePageLeafDesc(pa + 5ull * kPageBytes, kLeafGpuUnprivNonExec));
    CHECK_EQ(synth[2], MakePageLeafDesc(pa + 7ull * kPageBytes, kLeafGpuUnprivNonExec));

    /* In-place block overwrite sets overwroteValid = TRUE */
    CHECK_STATUS(pt.Map(va + kBlockBytes, 0x48000000ull, (BYTES)kBlockBytes, kLeafGpuUnpriv,
                        &overwrote),
                 IoSmmuStatus::Ok);
    CHECK(overwrote);
    CHECK_EQ(pt.L3Count(), 0u);
    CHECK_EQ(pt.LargeMapCount(), 5ull);

    /* Partial 4K unmap inside block 0 -> splits block 0, preserves 511 pages + PXN/UXN */
    CHECK_STATUS(pt.Unmap(va + 3ull * kPageBytes, (BYTES)kPageBytes), IoSmmuStatus::Ok);
    CHECK(pt.TakeBlockUnmapFlag());
    CHECK(!pt.TakeBlockUnmapFlag()); /* cleared by Take */
    CHECK_EQ(pt.L3Count(), 1u);
    CHECK_EQ(ram.livePages, 3u);

    BOOL splitGood = TRUE;
    for (UINT32 i = 0; i < kEntriesPerTable; ++i) {
        CHECK_STATUS(pt.Describe(va + (UINT64)i * kPageBytes, &l1, &l2, &l3), IoSmmuStatus::Ok);
        if (i == 3u) {
            if (l3 != 0ull) splitGood = FALSE;
        } else if (l3 != MakePageLeafDesc(pa + (UINT64)i * kPageBytes, kLeafGpuUnprivNonExec)) {
            splitGood = FALSE;
        }
    }
    CHECK(splitGood);

    /* Whole-block unmap of block 2 -> clears L2 in place without allocating an L3 */
    CHECK_STATUS(pt.Unmap(va + 2ull * kBlockBytes, (BYTES)kBlockBytes), IoSmmuStatus::Ok);
    CHECK(pt.TakeBlockUnmapFlag());
    CHECK_EQ(pt.L3Count(), 1u);
    CHECK_EQ(pt.ReadL2Entry(va + 2ull * kBlockBytes), 0ull);

    /* Mixed blocks + split L3 audit passes */
    IoSmmuAuditReport rep{};
    CHECK_STATUS(pt.Audit(&rep), IoSmmuStatus::Ok);
    CHECK_EQ(rep.blocks2M, 2ull);  /* block 1 + block 3 remain */
    CHECK_EQ(rep.pages4K, 511ull); /* block 0 split minus 1 page */

    pt.Free();
    CHECK_EQ(ram.livePages, 0u);
    CHECK_EQ(ram.metaLive, 0u);
}

/* ============================================================================================
 * 5. Deferred Empty-L3 Reclamation (UAF Red Line)
 * ============================================================================================ */
VOID TestDeferredL3Reclaim()
{
    SECTION("5. Deferred empty-L3 reclamation (unlink -> post-TLBI drain)");

    FakePtRam ram;
    ram.Reset();
    IoSmmuPgtable pt;
    CHECK_STATUS(pt.Configure(ram.Ops(TRUE), 36u, 36u), IoSmmuStatus::Ok);
    CHECK_STATUS(pt.Alloc(), IoSmmuStatus::Ok);
    pt.SetReclaimEmptyL3(TRUE);
    CHECK(pt.ReclaimEmptyL3());

    const UINT64 va = 0x80000000ull;
    CHECK_STATUS(pt.Map(va, 0x40000000ull, 0x2000u, kLeafGpuUnpriv), IoSmmuStatus::Ok);
    CHECK_EQ(ram.livePages, 3u); /* root + L2 + L3 */

    /* Unmap 1 of 2 pages -> L3 still live */
    CHECK_STATUS(pt.Unmap(va, 0x1000u), IoSmmuStatus::Ok);
    CHECK_EQ(pt.RetiredL3Pending(), 0u);
    CHECK(IsTableDesc(pt.ReadL2Entry(va)));

    /* Unmap 2nd page -> unlinked from L2, queued in retiredL3_, NOT freed before Drain */
    CHECK_STATUS(pt.Unmap(va + 0x1000ull, 0x1000u), IoSmmuStatus::Ok);
    CHECK_EQ(pt.ReadL2Entry(va), 0ull);
    CHECK_EQ(pt.RetiredL3Pending(), 1u);
    CHECK_EQ(pt.ReclaimedL3Count(), 0ull);
    CHECK_EQ(ram.livePages, 3u); /* still held until TLBI + Drain! */

    /* Post-TLBI drain frees the L3 back to allocator */
    CHECK_EQ(pt.DrainRetiredL3(), 1u);
    CHECK_EQ(pt.RetiredL3Pending(), 0u);
    CHECK_EQ(pt.ReclaimedL3Count(), 1ull);
    CHECK_EQ(ram.livePages, 2u); /* root + L2 */

    /* Queue cap test: unmap 35 single-page L3 windows -> 32 retired, 3 stay safely on tree */
    for (UINT32 i = 0; i < 35u; ++i) {
        CHECK_STATUS(pt.Map(va + (UINT64)i * kBlockBytes, 0x40000000ull + (UINT64)i * kPageBytes,
                            0x1000u, kLeafGpuUnpriv),
                     IoSmmuStatus::Ok);
    }
    CHECK_EQ(pt.L3Count(), 35u);
    for (UINT32 i = 0; i < 35u; ++i) {
        CHECK_STATUS(pt.Unmap(va + (UINT64)i * kBlockBytes, 0x1000u), IoSmmuStatus::Ok);
    }
    CHECK_EQ(pt.RetiredL3Pending(), IoSmmuPgtable::kRetiredMax);
    CHECK_EQ(pt.L3Count(), 3u);
    CHECK_EQ(pt.DrainRetiredL3(), IoSmmuPgtable::kRetiredMax);
    CHECK_EQ(pt.RetiredL3Pending(), 0u);

    pt.Free();
    CHECK_EQ(ram.livePages, 0u);
    CHECK_EQ(ram.metaLive, 0u);
}

/* ============================================================================================
 * 6. Shared L1 Subtree Protection (GAP-22 Phase 2)
 * ============================================================================================ */
VOID TestSharedL1Subtree()
{
    SECTION("6. Shared L1 subtree protection (EnsureL2 / BindSharedL1 / UBSan >=64)");

    FakePtRam ram;
    ram.Reset();
    IoSmmuPgtable kernPt;
    IoSmmuPgtable procPt;
    CHECK_STATUS(kernPt.Configure(ram.Ops(TRUE), 39u, 36u), IoSmmuStatus::Ok);
    CHECK_STATUS(procPt.Configure(ram.Ops(TRUE), 39u, 36u), IoSmmuStatus::Ok);
    CHECK_STATUS(kernPt.Alloc(), IoSmmuStatus::Ok);
    CHECK_STATUS(procPt.Alloc(), IoSmmuStatus::Ok);

    UINT64 kernL1Desc = 0ull;
    CHECK_STATUS(kernPt.EnsureL2(1u, &kernL1Desc), IoSmmuStatus::Ok);
    CHECK(IsTableDesc(kernL1Desc));
    CHECK_STATUS(kernPt.Map(0x61000000ull, 0x30000000ull, 0x1000u, kLeafGpuPriv),
                 IoSmmuStatus::Ok);

    /* Reject malformed BindSharedL1 descriptors */
    CHECK_STATUS(procPt.BindSharedL1(1u, 0ull), IoSmmuStatus::Argument);
    CHECK_STATUS(procPt.BindSharedL1(1u, kernL1Desc & ~2ull), IoSmmuStatus::Argument); /* block */
    CHECK_STATUS(procPt.BindSharedL1(1u, kernL1Desc | 0x40ull), IoSmmuStatus::Argument); /* dirty bits */
    CHECK_STATUS(procPt.BindSharedL1(1u, MakeTableDesc(procPt.RootPa())), IoSmmuStatus::Argument); /* self */

    /* Valid bind */
    CHECK_STATUS(procPt.BindSharedL1(1u, kernL1Desc), IoSmmuStatus::Ok);
    CHECK(procPt.HasSharedL1(1u));
    CHECK(!procPt.HasSharedL1(2u));
    /* High L1 index >= 64 must not trigger shift UB under UBSan */
    CHECK(!procPt.HasSharedL1(100u));
    CHECK(!procPt.HasSharedL1(512u));
    CHECK_EQ(procPt.Root()[1], kernL1Desc);

    /* Proc table cannot Map, MapScatter, Unmap, or EnsureL2 in L1[1] */
    const UINT64 dummyPa = 0x31000000ull;
    CHECK_STATUS(procPt.Map(0x61000000ull, dummyPa, 0x1000u, kLeafGpuUnpriv),
                 IoSmmuStatus::SharedProtected);
    CHECK_STATUS(procPt.MapScatter(0x61000000ull, &dummyPa, 1u, kLeafGpuUnpriv),
                 IoSmmuStatus::SharedProtected);
    CHECK_STATUS(procPt.Unmap(0x61000000ull, 0x1000u), IoSmmuStatus::SharedProtected);
    UINT64 outDesc = 0ull;
    CHECK_STATUS(procPt.EnsureL2(1u, &outDesc), IoSmmuStatus::SharedProtected);

    /* Private user window L1[2] maps cleanly; cannot BindSharedL1 over private L1[2] */
    CHECK_STATUS(procPt.Map(0x80000000ull, 0x40000000ull, 0x1000u, kLeafGpuUnpriv),
                 IoSmmuStatus::Ok);
    CHECK_STATUS(procPt.BindSharedL1(2u, kernL1Desc), IoSmmuStatus::Argument);

    /* Self-audit on procPt validates L1[1] desc format and walks private L1[2] */
    IoSmmuAuditReport rep{};
    CHECK_STATUS(procPt.Audit(&rep), IoSmmuStatus::Ok);
    CHECK_EQ(rep.l2Tables, 1u);
    CHECK_EQ(rep.l3Tables, 1u);
    CHECK_EQ(rep.pages4K, 1ull);

    /* Freeing procPt must NOT free kernel's L2 */
    const UINT32 beforeProcFree = ram.livePages;
    procPt.Free();
    CHECK_EQ(ram.livePages, beforeProcFree - 3u); /* proc root + proc L2 + proc L3 */
    CHECK_STATUS(kernPt.Audit(&rep), IoSmmuStatus::Ok);
    CHECK_EQ(rep.pages4K, 1ull);

    kernPt.Free();
    CHECK_EQ(ram.livePages, 0u);
    CHECK_EQ(ram.metaLive, 0u);
}

/* ============================================================================================
 * 7. Table-Pool Physical Range Protection (I-1)
 * ============================================================================================ */
VOID TestPoolSelfMapGuard()
{
    SECTION("7. Table-pool self-map rejection (I-1)");

    FakePtRam ram;
    ram.Reset();
    IoSmmuPgtable pt;
    CHECK_STATUS(pt.Configure(ram.Ops(TRUE), 36u, 36u), IoSmmuStatus::Ok);
    const UINT64 poolBase = FakePtRam::kPoolBasePa;
    const UINT64 poolBytes = ram.PoolBytes();
    CHECK_STATUS(pt.SetPoolRange(poolBase, poolBytes), IoSmmuStatus::Ok);
    CHECK_STATUS(pt.Alloc(), IoSmmuStatus::Ok);

    /* Exact overlap, partial leading overlap, partial trailing overlap, enclosing range */
    CHECK_STATUS(pt.Map(0x80000000ull, poolBase, 0x1000u, kLeafGpuUnpriv),
                 IoSmmuStatus::PoolOverlap);
    CHECK_STATUS(pt.Map(0x80000000ull, poolBase - 0x1000ull, 0x2000u, kLeafGpuUnpriv),
                 IoSmmuStatus::PoolOverlap);
    CHECK_STATUS(pt.Map(0x80000000ull, poolBase + poolBytes - 0x1000ull, 0x2000u, kLeafGpuUnpriv),
                 IoSmmuStatus::PoolOverlap);
    CHECK_STATUS(pt.Map(0x80000000ull, poolBase - 0x10000ull, (BYTES)(poolBytes + 0x20000ull),
                        kLeafGpuUnpriv),
                 IoSmmuStatus::PoolOverlap);
    CHECK_EQ(ram.livePages, 1u); /* zero tables allocated on rejected calls */
    CHECK(!pt.IsPoisoned());

    /* Adjacent non-overlapping mappings right before & after the pool succeed */
    CHECK_STATUS(pt.Map(0x80000000ull, poolBase - 0x1000ull, 0x1000u, kLeafGpuUnpriv),
                 IoSmmuStatus::Ok);
    CHECK_STATUS(pt.Map(0x80001000ull, poolBase + poolBytes, 0x1000u, kLeafGpuUnpriv),
                 IoSmmuStatus::Ok);

    /* Even with ClearPoolRanges(), mapping root_.pa or an L2 table PA is still refused */
    pt.ClearPoolRanges();
    CHECK_STATUS(pt.Map(0x80002000ull, pt.RootPa(), 0x1000u, kLeafGpuUnpriv),
                 IoSmmuStatus::PoolOverlap);
    const UINT64 l2Pa = DescOutputPa(pt.Root()[2]);
    CHECK_STATUS(pt.Map(0x80003000ull, l2Pa, 0x1000u, kLeafGpuUnpriv), IoSmmuStatus::PoolOverlap);

    pt.Free();
    CHECK_EQ(ram.livePages, 0u);
    CHECK_EQ(ram.metaLive, 0u);
}

/* ============================================================================================
 * 8. Failure Poisoning: Clean Pass-1 Rollback + Automatic & Forced Poisoning
 * ============================================================================================ */
VOID TestRollbackAndPoisoning()
{
    SECTION("8. Clean Pass-1 OOM rollback + automatic & forced poisoning");

    /* 8A: Clean rollback on Map Pass-1 OOM (leaves table UNPOISONED and leaks 0 pages) */
    {
        FakePtRam ram;
        ram.Reset(/*cap=*/4u); /* 1 root + 3 left: 1 L2 + 2 L3 fit, 4 L3 (8 MiB) fails */
        IoSmmuPgtable pt;
        CHECK_STATUS(pt.Configure(ram.Ops(TRUE), 36u, 36u), IoSmmuStatus::Ok);
        CHECK_STATUS(pt.Alloc(), IoSmmuStatus::Ok);
        CHECK_EQ(ram.livePages, 1u);

        CHECK_STATUS(pt.Map(0x80000000ull, 0x40000000ull, (BYTES)(4u * kBlockBytes), kLeafGpuUnpriv),
                     IoSmmuStatus::OutOfMemory);
        CHECK(!pt.IsPoisoned());
        CHECK_EQ(ram.livePages, 1u); /* newly created L2 + 2 L3 cleanly rolled back! */
        CHECK_EQ(pt.L2Count(), 0u);
        CHECK_EQ(pt.L3Count(), 0u);
        CHECK_EQ(pt.Root()[2], 0ull);

        /* Table stays usable: a smaller Map that fits succeeds */
        CHECK_STATUS(pt.Map(0x80000000ull, 0x40000000ull, 0x2000u, kLeafGpuUnpriv),
                     IoSmmuStatus::Ok);
        CHECK_EQ(ram.livePages, 3u); /* root + 1 L2 + 1 L3 */
        pt.Free();
        CHECK_EQ(ram.livePages, 0u);
    }

    /* 8B: Clean rollback on MapScatter Pass-1 OOM */
    {
        FakePtRam ram;
        ram.Reset(/*cap=*/3u); /* root + 1 L2 + 1 L3 = 3; 513 pages needs 2 L3 -> OOM */
        IoSmmuPgtable pt;
        CHECK_STATUS(pt.Configure(ram.Ops(TRUE), 36u, 36u), IoSmmuStatus::Ok);
        CHECK_STATUS(pt.Alloc(), IoSmmuStatus::Ok);
        UINT64 pas[513]{};
        for (UINT32 i = 0; i < 513u; ++i) pas[i] = 0x40000000ull + (UINT64)i * kPageBytes;
        CHECK_STATUS(pt.MapScatter(0x80000000ull, pas, 513u, kLeafGpuUnpriv),
                     IoSmmuStatus::OutOfMemory);
        CHECK(!pt.IsPoisoned());
        CHECK_EQ(ram.livePages, 1u);
        pt.Free();
        CHECK_EQ(ram.livePages, 0u);
    }

    /* 8C: Automatic poisoning on mid-Unmap partial-block split OOM after modifying entries */
    {
        FakePtRam ram;
        ram.Reset(/*cap=*/3u); /* root + 1 L2 + 1 L3 = 3 (0 pages left for block split!) */
        IoSmmuPgtable pt;
        CHECK_STATUS(pt.Configure(ram.Ops(TRUE), 36u, 36u), IoSmmuStatus::Ok);
        CHECK_STATUS(pt.Alloc(), IoSmmuStatus::Ok);
        pt.SetLargePages(TRUE);

        /* Map 4K page in window 0 (uses L2 + L3 -> 3/3 pages used) + 2 MiB block in window 1 */
        CHECK_STATUS(pt.Map(0x80000000ull, 0x40000000ull, 0x1000u, kLeafGpuUnpriv),
                     IoSmmuStatus::Ok);
        CHECK_STATUS(pt.Map(0x80200000ull, 0x40200000ull, (BYTES)kBlockBytes, kLeafGpuUnpriv),
                     IoSmmuStatus::Ok);
        CHECK_EQ(ram.livePages, 3u);

        /* Unmap spanning window 0 (clears 4K leaf -> modifiedAny=TRUE) into partial window 1
         * (needs L3 to split block -> OOM!). Cannot restore cleared window-0 leaf -> POISONS! */
        CHECK_STATUS(pt.Unmap(0x80000000ull, (BYTES)(kBlockBytes + kPageBytes)),
                     IoSmmuStatus::OutOfMemory);
        CHECK(pt.IsPoisoned());

        /* Even if allocator capacity is restored, every mutating op refuses with Poisoned */
        ram.limitPages = FakePtRam::kMaxPages;
        const UINT64 pa = 0x50000000ull;
        UINT64 desc = 0ull;
        CHECK_STATUS(pt.Map(0x80400000ull, pa, 0x1000u, kLeafGpuUnpriv), IoSmmuStatus::Poisoned);
        CHECK_STATUS(pt.MapScatter(0x80400000ull, &pa, 1u, kLeafGpuUnpriv), IoSmmuStatus::Poisoned);
        CHECK_STATUS(pt.Unmap(0x80000000ull, 0x1000u), IoSmmuStatus::Poisoned);
        CHECK_STATUS(pt.EnsureL2(3u, &desc), IoSmmuStatus::Poisoned);
        CHECK_STATUS(pt.BindSharedL1(3u, MakeTableDesc(0x10000000ull)), IoSmmuStatus::Poisoned);

        /* Diagnostics still work while poisoned */
        UINT64 l1 = 0, l2 = 0, l3 = 0;
        CHECK_STATUS(pt.Describe(0x80200000ull, &l1, &l2, &l3), IoSmmuStatus::Ok);
        CHECK(IsBlockDesc(l2));

        /* Reset() clears poison and allows clean re-Alloc() + Map() */
        pt.Reset();
        CHECK(!pt.IsPoisoned());
        CHECK_EQ(ram.livePages, 0u);
        CHECK_STATUS(pt.Alloc(), IoSmmuStatus::Ok);
        CHECK_STATUS(pt.Map(0x80000000ull, 0x40000000ull, 0x1000u, kLeafGpuUnpriv),
                     IoSmmuStatus::Ok);
        pt.Free();
        CHECK_EQ(ram.livePages, 0u);
    }

    /* 8D: Automatic poisoning when Pass-1 OOM rollback fails (freePage == nullptr) */
    {
        FakePtRam ram;
        ram.Reset(/*cap=*/3u);
        IoSmmuPgtable pt;
        CHECK_STATUS(pt.Configure(ram.Ops(/*withMeta=*/TRUE, /*withFree=*/FALSE), 36u, 36u),
                     IoSmmuStatus::Ok);
        CHECK_STATUS(pt.Alloc(), IoSmmuStatus::Ok);
        /* Needs root(done) + L2 + 2 L3, only 2 left -> allocates L2 + 1 L3, fails 2nd L3,
         * cannot free newly allocated pages -> poisons table! */
        CHECK_STATUS(pt.Map(0x80000000ull, 0x40000000ull, (BYTES)(2u * kBlockBytes), kLeafGpuUnpriv),
                     IoSmmuStatus::OutOfMemory);
        CHECK(pt.IsPoisoned());
        CHECK_STATUS(pt.Map(0x80000000ull, 0x40000000ull, 0x1000u, kLeafGpuUnpriv),
                     IoSmmuStatus::Poisoned);
        pt.Reset();
        CHECK(!pt.IsPoisoned());
    }

    /* 8E: Explicit Poison() + Reset() */
    {
        FakePtRam ram;
        ram.Reset();
        IoSmmuPgtable pt;
        CHECK_STATUS(pt.Configure(ram.Ops(TRUE), 36u, 36u), IoSmmuStatus::Ok);
        CHECK_STATUS(pt.Alloc(), IoSmmuStatus::Ok);
        pt.Poison();
        CHECK(pt.IsPoisoned());
        CHECK_STATUS(pt.Map(0x80000000ull, 0x40000000ull, 0x1000u, kLeafGpuUnpriv),
                     IoSmmuStatus::Poisoned);
        CHECK_STATUS(pt.Unmap(0x80000000ull, 0x1000u), IoSmmuStatus::Poisoned);
        pt.Reset();
        CHECK(!pt.IsPoisoned());
        CHECK_EQ(ram.livePages, 0u);
    }
}

/* ============================================================================================
 * 9. Read-Budgeted Physical Page-Table Graph Auditor (IoSmmuAudit, I-1)
 * ============================================================================================ */
VOID TestPhysicalGraphAudit()
{
    SECTION("9. Read-budgeted physical graph auditor (IoSmmuAudit)");

    FakePtRam ram;
    const auto makeCfg = [](UINT64 rootPa, UINT32 inputBits = 36u, UINT32 outputBits = 36u,
                                UINT32 budget = 64u, const IoSmmuPhysRange *pool = nullptr,
                                UINT32 poolCount = 0u) {
        IoSmmuAuditConfig cfg{};
        cfg.rootPa = rootPa;
        cfg.inputBits = inputBits;
        cfg.outputBits = outputBits;
        cfg.poolRanges = pool;
        cfg.poolRangeCount = poolCount;
        cfg.maxTableReads = budget;
        cfg.allowBlocks2M = TRUE;
        cfg.allowBlocks1G = FALSE;
        return cfg;
    };

    /* 9A: Valid mixed graph (root + L2 + 2xL3 + 1x2M block + 3x4K pages) with explicit scratch */
    {
        ram.Reset();
        const UINT64 rootPa = ram.PagePa(0u);
        const UINT64 l2Pa = ram.PagePa(1u);
        const UINT64 l3aPa = ram.PagePa(2u);
        const UINT64 l3bPa = ram.PagePa(3u);

        ram.pages[0][2] = MakeTableDesc(l2Pa);
        ram.pages[1][0] = MakeTableDesc(l3aPa);
        ram.pages[1][1] = MakeBlock2MDesc(0x40200000ull, kLeafGpuUnpriv);
        ram.pages[1][2] = MakeTableDesc(l3bPa);
        ram.pages[2][0] = MakePageLeafDesc(0x40000000ull, kLeafGpuUnpriv);
        ram.pages[2][1] = MakePageLeafDesc(0x40001000ull, kLeafGpuUnpriv);
        ram.pages[3][7] = MakePageLeafDesc(0x40407000ull, kLeafGpuPriv);

        const IoSmmuPhysRange pool{FakePtRam::kPoolBasePa, ram.PoolBytes()};
        IoSmmuAuditScratch scratch{};
        IoSmmuAuditConfig cfg = makeCfg(rootPa, 36u, 36u, 4u, &pool, 1u);
        cfg.scratch = &scratch;
        IoSmmuAuditReport rep{};
        CHECK_STATUS(IoSmmuAudit(cfg, &FakePtRam::ReadPage, &ram, &rep), IoSmmuStatus::Ok);
        CHECK_EQ(rep.tablesRead, 4u);
        CHECK_EQ(rep.l2Tables, 1u);
        CHECK_EQ(rep.l3Tables, 2u);
        CHECK_EQ(rep.pages4K, 3ull);
        CHECK_EQ(rep.blocks2M, 1ull);

        /* Read budget exhaustion: budget=3 on a 4-table graph must fail at table 4 */
        cfg.maxTableReads = 3u;
        CHECK_STATUS(IoSmmuAudit(cfg, &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::BudgetExceeded);
        CHECK_EQ(rep.tablesRead, 3u);

        cfg.maxTableReads = 0u;
        CHECK_STATUS(IoSmmuAudit(cfg, &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::BudgetExceeded);
        CHECK_EQ(rep.tablesRead, 0u);

        /* I/O read failure */
        cfg.maxTableReads = 10u;
        ram.failNextRead = TRUE;
        CHECK_STATUS(IoSmmuAudit(cfg, &FakePtRam::ReadPage, &ram, &rep), IoSmmuStatus::IoError);
    }

    /* 9B: Cycle detection — DPU's l1[0] = self hack! */
    {
        ram.Reset();
        const UINT64 rootPa = ram.PagePa(0u);
        ram.pages[0][0] = MakeTableDesc(rootPa); /* l1[0] = self */
        IoSmmuAuditReport rep{};
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::CycleDetected);
        CHECK_EQ(rep.offendingLevel, 1u);
        CHECK_EQ(rep.offendingVa, 0ull);
        CHECK_EQ(rep.offendingDesc, MakeTableDesc(rootPa));
    }

    /* 9C: Cycle detection — L2 -> root L1, L2 -> self, and L2 -> sibling L2 */
    {
        ram.Reset();
        const UINT64 rootPa = ram.PagePa(0u);
        const UINT64 l2aPa = ram.PagePa(1u);
        const UINT64 l2bPa = ram.PagePa(2u);
        ram.pages[0][0] = MakeTableDesc(l2aPa);
        ram.pages[0][1] = MakeTableDesc(l2bPa);
        ram.pages[1][3] = MakeTableDesc(rootPa); /* L2 -> root cycle */
        IoSmmuAuditReport rep{};
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::CycleDetected);
        CHECK_EQ(rep.offendingLevel, 2u);
        CHECK_EQ(rep.offendingVa, 3ull * kBlockBytes);

        ram.pages[1][3] = MakeTableDesc(l2aPa); /* L2 -> self cycle */
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::CycleDetected);
        CHECK_EQ(rep.offendingLevel, 2u);

        ram.pages[1][3] = MakeTableDesc(l2bPa); /* L2 -> sibling L2 cycle risk */
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::CycleDetected);
    }

    /* 9D: Table-pool aliasing (L3 leaf -> pool, L3 leaf -> table page without poolRanges,
     *     2 MiB block -> table page, duplicate L1/L2 table pointers) */
    {
        ram.Reset();
        const UINT64 rootPa = ram.PagePa(0u);
        const UINT64 l2Pa = ram.PagePa(1u);
        const UINT64 l3Pa = ram.PagePa(2u);
        const UINT64 l3SiblingPa = ram.PagePa(3u);
        ram.pages[0][0] = MakeTableDesc(l2Pa);
        ram.pages[1][0] = MakeTableDesc(l3Pa);
        ram.pages[1][1] = MakeTableDesc(l3SiblingPa);
        /* L3[0] aliases spare pool page 20 -> caught by poolRanges */
        ram.pages[2][5] = MakePageLeafDesc(ram.PagePa(20u), kLeafGpuUnpriv);
        const IoSmmuPhysRange pool{FakePtRam::kPoolBasePa, ram.PoolBytes()};
        IoSmmuAuditReport rep{};
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa, 36u, 36u, 64u, &pool, 1u),
                                 &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::TableAlias);
        CHECK_EQ(rep.offendingLevel, 3u);
        CHECK_EQ(rep.offendingVa, 5ull * kPageBytes);

        /* Without poolRanges: L3[0] aliasing sibling L3 page 3 (not yet read!) STILL caught! */
        ram.pages[2][5] = MakePageLeafDesc(l3SiblingPa, kLeafGpuUnpriv);
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::TableAlias);
        CHECK_EQ(rep.offendingLevel, 3u);

        /* 2 MiB block enclosing rootPa (0x90000000) -> caught as TableAlias */
        ram.pages[2][5] = 0ull;
        ram.pages[1][4] = MakeBlock2MDesc(FakePtRam::kPoolBasePa, kLeafGpuUnpriv);
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::TableAlias);
        CHECK_EQ(rep.offendingLevel, 2u);

        /* Duplicate L3 table reference across two L2 entries */
        ram.pages[1][4] = MakeTableDesc(l3Pa);
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::TableAlias);
        CHECK_EQ(rep.offendingLevel, 2u);
    }

    /* 9E: OA overflow (outputBits = 36) & RES0 [51:48] */
    {
        ram.Reset();
        const UINT64 rootPa = ram.PagePa(0u);
        const UINT64 l2Pa = ram.PagePa(1u);
        const UINT64 l3Pa = ram.PagePa(2u);
        ram.pages[0][0] = MakeTableDesc(l2Pa);
        ram.pages[1][0] = MakeTableDesc(l3Pa);
        ram.pages[2][1] = MakePageLeafDesc(1ull << 36, kLeafGpuUnpriv); /* 64 GiB >= 2^36 */
        IoSmmuAuditReport rep{};
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa, 36u, 36u), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::OutputRange);
        CHECK_EQ(rep.offendingLevel, 3u);
        CHECK_EQ(rep.offendingVa, kPageBytes);

        /* RES0 bits [51:48] non-zero even under outputBits = 48 */
        ram.pages[2][1] = MakePageLeafDesc(0x40000000ull, kLeafGpuUnpriv) | (1ull << 48);
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa, 36u, 48u), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::OutputRange);
    }

    /* 9F: Bad alignment (unaligned root, table desc with lower bits, misaligned 2M block) */
    {
        ram.Reset();
        const UINT64 rootPa = ram.PagePa(0u);
        const UINT64 l2Pa = ram.PagePa(1u);
        IoSmmuAuditReport rep{};
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa + 0x100ull), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::BadAlignment);

        ram.pages[0][0] = MakeTableDesc(l2Pa) | 0x40ull; /* stray lower attr bits on L1 table */
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::BadAlignment);
        CHECK_EQ(rep.offendingLevel, 1u);

        ram.pages[0][0] = MakeTableDesc(l2Pa);
        ram.pages[1][0] = 0x40001000ull | 0xE41ull; /* 2M block with bit 12 set! */
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::BadAlignment);
        CHECK_EQ(rep.offendingLevel, 2u);
    }

    /* 9G: Illegal descriptor types (L3 0b01 reserved, L3 0b10, L1 block, out-of-IA L1, L2 block disabled) */
    {
        ram.Reset();
        const UINT64 rootPa = ram.PagePa(0u);
        const UINT64 l2Pa = ram.PagePa(1u);
        const UINT64 l3Pa = ram.PagePa(2u);
        ram.pages[0][0] = MakeTableDesc(l2Pa);
        ram.pages[1][0] = MakeTableDesc(l3Pa);
        ram.pages[2][2] = 0x40002000ull | 0xE41ull; /* L3 0b01 RESERVED! */
        IoSmmuAuditReport rep{};
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::InvalidDesc);
        CHECK_EQ(rep.offendingLevel, 3u);
        CHECK_EQ(rep.offendingVa, 2ull * kPageBytes);
        CHECK_EQ(rep.offendingDesc, 0x40002E41ull);

        ram.pages[2][2] = 0x40002002ull; /* L3 0b10 invalid */
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::InvalidDesc);
        CHECK_EQ(rep.offendingLevel, 3u);

        /* L1 1 GiB block rejected by default */
        ram.pages[2][2] = 0ull;
        ram.pages[0][1] = 0x40000000ull | 0xE41ull;
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::InvalidDesc);
        CHECK_EQ(rep.offendingLevel, 1u);

        /* Out-of-inputBits L1 entry (L1[4] non-zero under 32-bit IA) */
        ram.pages[0][1] = 0ull;
        ram.pages[0][4] = MakeTableDesc(ram.PagePa(5u));
        CHECK_STATUS(IoSmmuAudit(makeCfg(rootPa, 32u, 36u), &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::InvalidDesc);
        CHECK_EQ(rep.offendingLevel, 1u);

        /* L2 2 MiB block rejected when allowBlocks2M == FALSE */
        ram.pages[0][4] = 0ull;
        ram.pages[1][1] = MakeBlock2MDesc(0x40200000ull, kLeafGpuUnpriv);
        IoSmmuAuditConfig noBlocksCfg = makeCfg(rootPa);
        noBlocksCfg.allowBlocks2M = FALSE;
        CHECK_STATUS(IoSmmuAudit(noBlocksCfg, &FakePtRam::ReadPage, &ram, &rep),
                     IoSmmuStatus::InvalidDesc);
        CHECK_EQ(rep.offendingLevel, 2u);
    }
}

} /* namespace */

int main()
{
    TestFormatAndProfiles();
    Test4KMapUnmapAndZeroHeap();
    TestMapScatter();
    TestLargePages2M();
    TestDeferredL3Reclaim();
    TestSharedL1Subtree();
    TestPoolSelfMapGuard();
    TestRollbackAndPoisoning();
    TestPhysicalGraphAudit();

    if (gFailures > 0) {
        std::printf("pgtable_test: FAILED (%d failures out of %d checks)\n", gFailures, gChecks);
        return 1;
    }
    std::printf("pgtable_test: PASS (%d checks)\n", gChecks);
    return 0;
}

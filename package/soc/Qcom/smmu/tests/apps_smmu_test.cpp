/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Exhaustive host unit tests for package/soc/Qcom/smmu/QcomAppsSmmu.{h,cpp} (Wave 3 W3-2):
 *   1. Pure helpers (QcomSmmuStreamsOverlap, QcomSmmuAddressBits, QcomSmmuDmaFitsIdr2) &
 *      Adopt() geometry / CLIENTPD / idempotency gates
 *   2. Adopt() R2 red line: immutable UEFI MDSS translating SMR+CB, busy banks (TTBR0/VMID/
 *      S2-CBAR/orphan S2CR), and dirty XBL CB72 (SCTLR=0x1E79471A)
 *   3. Multi-stream shared bypass (USB 0x0000, UFS 0x00E0 with quiesced exact-SMR release,
 *      ADSP 0x1801), SCTLR.M=1 guard & downward fallback (D1-2), S2CR-before-SMR write order,
 *      keepIfTranslating, immutable/masked protection, and DetachBypass shared-bank preservation
 *   4. Stage-1 translating domains: WiFi (0x1C01, MMU-500 int-008/int-009 tolerances,
 *      CACHE_LOCK clear, ACTLR.CPRE clear after SCTLR.M=1), Video (0x2100/0x0400, ACTLR=0x103),
 *      DPU cold-boot fresh and warm-boot adopt (0x0820/0x0402, ACTLR=0x103, TTBCR2=0x38011,
 *      SCTLR=0x61), and clean DestroyTranslateDomain
 *   5. Atomic rollback on register write refusal, readback mismatch, TLB sync timeout, S2CR/SMR
 *      write refusal, and sticky CACHE_LOCK (zero leaked slots/banks, prior regs restored)
 *   6. Localized per-bank TLBI (InvalidateDomainTlb, InvalidateDomainIova <=16 & >16 pages,
 *      leafOnly vs non-leaf, hi32-before-lo32 order, ZERO writes to GR0_TLBIALLNSNH anywhere!)
 *   7. ReadFaultDiag, ClearFault (stalled RESUME + W1C FSR), GetGeometry, ReadSnapshot,
 *      ReadSmrInfo, ReadCbInfo, FindStream, and ReadReg32.
 */
#include "QcomAppsSmmu.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace dagu_qcom;

namespace {

INT32 gChecks = 0;
INT32 gFailures = 0;
UINT64 gGlobalTlbiWritesAcrossSuite = 0ull;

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

#define CHECK_STATUS(got, want)                                                                 \
    do {                                                                                        \
        ++gChecks;                                                                              \
        const QcomSmmuStatus _g = (got);                                                        \
        const QcomSmmuStatus _w = (want);                                                       \
        if (_g != _w) {                                                                         \
            ++gFailures;                                                                        \
            std::printf("FAIL %s:%d: %s got %s (%d) want %s (%d)\n", __FILE__, __LINE__,        \
                        #got, QcomSmmuStatusName(_g), (int)_g, QcomSmmuStatusName(_w), (int)_w);\
        }                                                                                       \
    } while (0)

#define SECTION(name) std::printf("== %s\n", name)

/* ============================================================================================
 * Faithful Fake SM8250-AC Apps SMMU Register File + Write Trace + TZ/MMU-500 Quirk Modes
 * ============================================================================================ */

struct WriteEntry {
    UINT32 off;
    UINT64 val;
    UINT8 width;
};

struct FakeAppsSmmu {
    static constexpr UINT32 kWordCount = kAppsSmmuSize / 4u;
    static constexpr UINT32 kMaxTrace = 4096u;
    static constexpr UINT32 kLiveIdr0 = 0x4C017E57u; /* S1TS=1, NUMSMRG=87 */
    static constexpr UINT32 kLiveIdr1 = 0x6000004Au; /* PAGESIZE=4K, pages=128, NUMCB=74 */
    static constexpr UINT32 kLiveIdr2 = 0x00001111u; /* PTFS_4K=1, IAS/OAS/UBS = 36-bit */
    static constexpr UINT32 kLivePages = 128u;
    static constexpr UINT32 kLiveNumSmr = 87u;
    static constexpr UINT32 kLiveNumCb = 74u;

    UINT32 regs[kWordCount]{};
    WriteEntry trace[kMaxTrace]{};
    UINT32 traceCount = 0u;
    UINT32 totalWrites = 0u;

    /* Quirk / fault injection knobs. */
    BOOL rejectNonZeroSmrMask = FALSE;
    BOOL rejectAllSmrWrites = FALSE;
    BOOL rejectAllS2crWrites = FALSE;
    UINT32 rejectRegOff = 0xFFFFFFFFu;
    BOOL mmu500Int008TbiSet = FALSE;
    BOOL mmu500Int009DropAsidPne = FALSE;
    UINT32 dropSctlrMOnBank = 0xFFFFFFFFu;
    BOOL stickyCacheLock = FALSE;
    BOOL stallTlbStatus = FALSE;
    UINT32 tlbStatusBusyPolls = 0u;
    UINT32 tlbBusyRemaining = 0u;
    BOOL failSecondTlbSync = FALSE;
    UINT32 tlbSyncCount = 0u;

    VOID Reset()
    {
        std::memset(regs, 0, sizeof(regs));
        traceCount = 0u;
        totalWrites = 0u;
        rejectNonZeroSmrMask = FALSE;
        rejectAllSmrWrites = FALSE;
        rejectAllS2crWrites = FALSE;
        rejectRegOff = 0xFFFFFFFFu;
        mmu500Int008TbiSet = FALSE;
        mmu500Int009DropAsidPne = FALSE;
        dropSctlrMOnBank = 0xFFFFFFFFu;
        stickyCacheLock = FALSE;
        stallTlbStatus = FALSE;
        tlbStatusBusyPolls = 0u;
        tlbBusyRemaining = 0u;
        failSecondTlbSync = FALSE;
        tlbSyncCount = 0u;

        regs[kSmmuRegScr0 / 4u] = 0x00000000u;
        regs[kSmmuRegAcr / 4u] = 0x00000000u;
        regs[kSmmuRegIdr0 / 4u] = kLiveIdr0;
        regs[kSmmuRegIdr1 / 4u] = kLiveIdr1;
        regs[kSmmuRegIdr2 / 4u] = kLiveIdr2;

        /* Untouched SM8250-AC banks boot with CBAR=0x10000, SCTLR=0xE0, ACTLR=0x3 (CPRE set). */
        for (UINT32 b = 0u; b < kLiveNumCb; ++b) {
            regs[SmmuCbarOff(b) / 4u] = IoSmmuCbFormat::kCbarBypass;
            regs[SmmuCba2rOff(b) / 4u] = 0u;
            regs[SmmuCbFrSynraOff(b) / 4u] = 0x00000100u | b;
            const UINT32 cb = SmmuCbPageOff(kLivePages, b);
            regs[(cb + kSmmuCbSctlr) / 4u] = 0x000000E0u;
            regs[(cb + kSmmuCbActlr) / 4u] = 0x00000003u; /* includes CPRE = BIT(1) */
        }
    }

    VOID ClearTrace()
    {
        traceCount = 0u;
        totalWrites = 0u;
    }

    UINT32 RawRd32(UINT32 off) const
    {
        if ((off & 3u) != 0u || off + 4u > kAppsSmmuSize) return 0u;
        return regs[off / 4u];
    }

    VOID RawWr32(UINT32 off, UINT32 val)
    {
        if ((off & 3u) != 0u || off + 4u > kAppsSmmuSize) return;
        regs[off / 4u] = val;
    }

    UINT64 RawRd64(UINT32 off) const
    {
        return ((UINT64)RawRd32(off + 4u) << 32u) | (UINT64)RawRd32(off);
    }

    VOID RawWr64(UINT32 off, UINT64 val)
    {
        RawWr32(off, (UINT32)(val & 0xFFFFFFFFu));
        RawWr32(off + 4u, (UINT32)(val >> 32u));
    }

    VOID RecordWrite(UINT32 off, UINT64 val, UINT8 width)
    {
        ++totalWrites;
        if (off == kSmmuRegTlbiAllNsnh || off == kSmmuRegTlbGSync) {
            ++gGlobalTlbiWritesAcrossSuite;
        }
        if (traceCount < kMaxTrace) {
            trace[traceCount].off = off;
            trace[traceCount].val = val;
            trace[traceCount].width = width;
            ++traceCount;
        }
    }

    INT32 FindFirstWrite(UINT32 off) const
    {
        for (UINT32 i = 0u; i < traceCount; ++i) {
            if (trace[i].off == off) return (INT32)i;
        }
        return -1;
    }

    INT32 FindLastWrite(UINT32 off) const
    {
        for (UINT32 n = traceCount; n > 0u; --n) {
            if (trace[n - 1u].off == off) return (INT32)(n - 1u);
        }
        return -1;
    }

    UINT32 CountWritesTo(UINT32 off) const
    {
        UINT32 count = 0u;
        for (UINT32 i = 0u; i < traceCount; ++i) {
            if (trace[i].off == off) ++count;
        }
        return count;
    }

    UINT32 CountWritesInRange(UINT32 lo, UINT32 hiExclusive) const
    {
        UINT32 count = 0u;
        for (UINT32 i = 0u; i < traceCount; ++i) {
            if (trace[i].off >= lo && trace[i].off < hiExclusive) ++count;
        }
        return count;
    }

    static UINT32 IoRd32(VOID *ctx, UINT32 off)
    {
        FakeAppsSmmu *f = static_cast<FakeAppsSmmu *>(ctx);
        if ((off & 3u) != 0u || off + 4u > kAppsSmmuSize) return 0u;

        /* Model CB_TLBSTATUS busy polling. */
        if (off >= kLivePages * kAppsSmmuPageBytes &&
            (off & (kAppsSmmuPageBytes - 1u)) == kSmmuCbTlbStatus) {
            if (f->stallTlbStatus) return kSmmuCbTlbStatusActive;
            if (f->failSecondTlbSync && f->tlbSyncCount >= 2u) return kSmmuCbTlbStatusActive;
            if (f->tlbBusyRemaining > 0u) {
                --f->tlbBusyRemaining;
                return kSmmuCbTlbStatusActive;
            }
            return 0u;
        }
        return f->regs[off / 4u];
    }

    static VOID IoWr32(VOID *ctx, UINT32 off, UINT32 val)
    {
        FakeAppsSmmu *f = static_cast<FakeAppsSmmu *>(ctx);
        f->RecordWrite(off, val, 4u);
        if ((off & 3u) != 0u || off + 4u > kAppsSmmuSize) return;

        if (off == f->rejectRegOff) return;

        if (off == kSmmuRegAcr && f->stickyCacheLock) {
            val |= kSmmuAcrCacheLock;
        }

        if (off >= kSmmuRegSmrBase && off < kSmmuRegSmrBase + 4u * kAppsSmmuMaxSmr) {
            if (f->rejectAllSmrWrites && (val & kSmmuSmrValid) != 0u) return;
            if (f->rejectNonZeroSmrMask && (val & kSmmuSmrValid) != 0u &&
                (((val >> kSmmuSmrMaskShift) & kSmmuSmrSidMask) != 0u)) {
                return; /* SM8250 TZ quirk: non-zero mask write silently dropped */
            }
        }

        if (off >= kSmmuRegS2crBase && off < kSmmuRegS2crBase + 4u * kAppsSmmuMaxSmr) {
            if (f->rejectAllS2crWrites && val != 0u) return;
        }

        if (off >= kLivePages * kAppsSmmuPageBytes) {
            const UINT32 bank = (off / kAppsSmmuPageBytes) - kLivePages;
            const UINT32 reg = off & (kAppsSmmuPageBytes - 1u);
            if (reg == kSmmuCbTlbSync) {
                ++f->tlbSyncCount;
                f->tlbBusyRemaining = f->tlbStatusBusyPolls;
                return;
            }
            if (reg == kSmmuCbFsr) {
                /* W1C semantics. */
                f->regs[off / 4u] &= ~val;
                return;
            }
            if (reg == kSmmuCbResume) {
                if ((val & kSmmuCbResumeTerminate) != 0u) {
                    const UINT32 fsrOff = off - kSmmuCbResume + kSmmuCbFsr;
                    f->regs[fsrOff / 4u] &= ~kSmmuCbFsrSs;
                }
                f->regs[off / 4u] = val;
                return;
            }
            if (reg == kSmmuCbTtbcr2 && f->mmu500Int008TbiSet) {
                val |= IoSmmuCbFormat::kTtbcr2TbiMask;
            }
            if (reg == kSmmuCbSctlr) {
                if (f->mmu500Int009DropAsidPne) {
                    val &= ~IoSmmuCbFormat::kSctlrAsidPne;
                }
                if (bank == f->dropSctlrMOnBank) {
                    val &= ~IoSmmuCbFormat::kSctlrM;
                }
            }
        }

        f->regs[off / 4u] = val;
    }

    QcomAppsSmmuIo MakeIo32Only()
    {
        QcomAppsSmmuIo io{};
        io.ctx = this;
        io.rd32 = &FakeAppsSmmu::IoRd32;
        io.wr32 = &FakeAppsSmmu::IoWr32;
        io.rd64 = nullptr; /* forces hi32-before-lo32 32-bit composition! */
        io.wr64 = nullptr;
        return io;
    }

    VOID Bind()
    {
        QcomAppsSmmu::ResetForTest();
        const QcomAppsSmmuIo io = MakeIo32Only();
        CHECK_STATUS(QcomAppsSmmu::BindHostIo(&io), QcomSmmuStatus::Ok);
    }
};

FakeAppsSmmu gFake;

/* ============================================================================================
 * Section 1: Pure Helpers & Geometry Validation
 * ============================================================================================ */
VOID TestPureHelpersAndGeometry()
{
    SECTION("1. Pure helpers, geometry validation & CLIENTPD");

    /* Stream overlap truth table. */
    CHECK(QcomSmmuStreamsOverlap(0x0820u, 0x0402u, 0x0C22u, 0x0000u) == TRUE);
    CHECK(QcomSmmuStreamsOverlap(0x0820u, 0x0402u, 0x0822u, 0x0000u) == TRUE);
    CHECK(QcomSmmuStreamsOverlap(0x0820u, 0x0402u, 0x0C20u, 0x0000u) == TRUE);
    CHECK(QcomSmmuStreamsOverlap(0x0820u, 0x0402u, 0x0820u, 0x0000u) == TRUE);
    CHECK(QcomSmmuStreamsOverlap(0x0820u, 0x0402u, 0x0821u, 0x0400u) == FALSE);
    CHECK(QcomSmmuStreamsOverlap(0x2100u, 0x0400u, 0x2500u, 0x0000u) == TRUE);
    CHECK(QcomSmmuStreamsOverlap(0x2100u, 0x0400u, 0x2100u, 0x0000u) == TRUE);
    CHECK(QcomSmmuStreamsOverlap(0x2100u, 0x0400u, 0x2101u, 0x0000u) == FALSE);
    CHECK(QcomSmmuStreamsOverlap(0x0000u, 0x0000u, 0x00E0u, 0x0000u) == FALSE);
    CHECK(QcomSmmuStreamsOverlap(0x1C01u, 0x0000u, 0x1801u, 0x0000u) == FALSE);
    CHECK(QcomSmmuStreamsOverlap(0x1800u, 0x000Fu, 0x1801u, 0x0000u) == TRUE);
    CHECK(QcomSmmuStreamsOverlap(0x8000u, 0x0000u, 0x0000u, 0x0000u) == TRUE); /* 15-bit SID */

    /* Stream coverage (superset) helper. */
    CHECK(QcomSmmuStreamCovers(0x0000u, 0x0000u, 0x0000u, 0x0000u) == TRUE);
    CHECK(QcomSmmuStreamCovers(0x0000u, 0x000Fu, 0x0000u, 0x0000u) == TRUE);
    CHECK(QcomSmmuStreamCovers(0x0820u, 0x0402u, 0x0822u, 0x0000u) == TRUE);
    CHECK(QcomSmmuStreamCovers(0x0820u, 0x0402u, 0x0820u, 0x0400u) == TRUE);
    CHECK(QcomSmmuStreamCovers(0x0000u, 0x0000u, 0x0000u, 0x0003u) == FALSE);
    CHECK(QcomSmmuStreamCovers(0x0820u, 0x0402u, 0x0820u, 0x0403u) == FALSE);
    CHECK(QcomSmmuStreamCovers(0x0001u, 0x0000u, 0x0000u, 0x0000u) == FALSE);
    CHECK(QcomSmmuStreamCovers(0x8000u, 0x0000u, 0x0000u, 0x0000u) == TRUE); /* 15-bit SID */

    /* IDR2 address width decode. */
    CHECK_EQ(QcomSmmuAddressBits(0u), 32u);
    CHECK_EQ(QcomSmmuAddressBits(1u), 36u);
    CHECK_EQ(QcomSmmuAddressBits(2u), 40u);
    CHECK_EQ(QcomSmmuAddressBits(3u), 42u);
    CHECK_EQ(QcomSmmuAddressBits(4u), 44u);
    CHECK_EQ(QcomSmmuAddressBits(5u), 48u);
    CHECK_EQ(QcomSmmuAddressBits(6u), 0u);
    CHECK_EQ(QcomSmmuAddressBits(15u), 0u);

    CHECK(QcomSmmuDmaFitsIdr2(FakeAppsSmmu::kLiveIdr2, 0x80000000ULL, 0x10000000ULL) == TRUE);
    CHECK(QcomSmmuDmaFitsIdr2(FakeAppsSmmu::kLiveIdr2, (1ULL << 36) - 4096ULL, 4096ULL) == TRUE);
    CHECK(QcomSmmuDmaFitsIdr2(FakeAppsSmmu::kLiveIdr2, (1ULL << 36) - 4096ULL, 8192ULL) == FALSE);
    CHECK(QcomSmmuDmaFitsIdr2(FakeAppsSmmu::kLiveIdr2, 1ULL << 36, 4096ULL) == FALSE);
    CHECK(QcomSmmuDmaFitsIdr2(FakeAppsSmmu::kLiveIdr2, 0x80000000ULL, 0ULL) == FALSE);

    /* Name tables. */
    CHECK(QcomSmmuStatusName(QcomSmmuStatus::Ok)[0] == 'O');
    CHECK(QcomSmmuStatusName(QcomSmmuStatus::ImmutableProtected)[0] == 'I');
    CHECK(QcomSmmuStatusName(QcomSmmuStatus::NotFound)[0] == 'N');
    CHECK(QcomSmmuOwnerName(QcomSmmuOwner::Bootloader)[0] == 'B');
    CHECK(QcomSmmuOwnerName(QcomSmmuOwner::SharedBypass)[0] == 'S');

    /* No IO bound -> NoWindow. */
    QcomAppsSmmu::ResetForTest();
    CHECK_STATUS(QcomAppsSmmu::Adopt(), QcomSmmuStatus::NoWindow);

    /* Invalid IO callbacks -> Argument. */
    QcomAppsSmmuIo badIo{};
    CHECK_STATUS(QcomAppsSmmu::BindHostIo(&badIo), QcomSmmuStatus::Argument);

    /* Bad geometries rejected. */
    gFake.Reset();
    gFake.RawWr32(kSmmuRegIdr0, FakeAppsSmmu::kLiveIdr0 & ~kSmmuIdr0S1Ts);
    gFake.Bind();
    CHECK_STATUS(QcomAppsSmmu::Adopt(), QcomSmmuStatus::UnsupportedGeom);

    gFake.Reset();
    gFake.RawWr32(kSmmuRegIdr2, FakeAppsSmmu::kLiveIdr2 & ~kSmmuIdr2Ptfs4K);
    gFake.Bind();
    CHECK_STATUS(QcomAppsSmmu::Adopt(), QcomSmmuStatus::UnsupportedGeom);

    gFake.Reset();
    gFake.RawWr32(kSmmuRegIdr1, FakeAppsSmmu::kLiveIdr1 | kSmmuIdr1PageSize64k);
    gFake.Bind();
    CHECK_STATUS(QcomAppsSmmu::Adopt(), QcomSmmuStatus::UnsupportedGeom);

    gFake.Reset();
    gFake.RawWr32(kSmmuRegIdr0, (FakeAppsSmmu::kLiveIdr0 & ~0xFFu) | 129u); /* > 128 SMR */
    gFake.Bind();
    CHECK_STATUS(QcomAppsSmmu::Adopt(), QcomSmmuStatus::UnsupportedGeom);

    gFake.Reset();
    gFake.RawWr32(kSmmuRegIdr1, (FakeAppsSmmu::kLiveIdr1 & ~0xFFu) | 1u); /* < 2 CB */
    gFake.Bind();
    CHECK_STATUS(QcomAppsSmmu::Adopt(), QcomSmmuStatus::UnsupportedGeom);

    gFake.Reset();
    gFake.RawWr32(kSmmuRegIdr1, (FakeAppsSmmu::kLiveIdr1 & ~0xFFu) | 90u); /* (128+90)*4K > 0xD0000 */
    gFake.Bind();
    CHECK_STATUS(QcomAppsSmmu::Adopt(), QcomSmmuStatus::UnsupportedGeom);

    gFake.Reset();
    gFake.RawWr32(kSmmuRegScr0, kSmmuScr0ClientPd);
    gFake.Bind();
    CHECK_STATUS(QcomAppsSmmu::Adopt(), QcomSmmuStatus::ClientPd);

    /* Valid SM8250-AC geometry succeeds with 0 writes and is idempotent. */
    gFake.Reset();
    gFake.Bind();
    CHECK_STATUS(QcomAppsSmmu::Adopt(), QcomSmmuStatus::Ok);
    CHECK_EQ(gFake.totalWrites, 0u);
    CHECK_STATUS(QcomAppsSmmu::Adopt(), QcomSmmuStatus::Ok);
    CHECK_EQ(gFake.totalWrites, 0u);

    QcomSmmuGeometry geom{};
    CHECK_STATUS(QcomAppsSmmu::GetGeometry(&geom), QcomSmmuStatus::Ok);
    CHECK(geom.adopted == TRUE);
    CHECK_EQ(geom.numSmr, FakeAppsSmmu::kLiveNumSmr);
    CHECK_EQ(geom.numCb, FakeAppsSmmu::kLiveNumCb);
    CHECK_EQ(geom.pages, 128u);
    CHECK_EQ(geom.cbBaseOff, 128u * 4096u);
    CHECK_EQ(geom.bypassBank, 73u);
    CHECK_EQ(geom.iasBits, 36u);
    CHECK_EQ(geom.oasBits, 36u);
    CHECK_EQ(geom.ubsBits, 36u);
}

/* ============================================================================================
 * Section 2: Adopt() R2 Red Line — Immutable UEFI MDSS, Busy Banks & Dirty XBL CB72
 * ============================================================================================ */
VOID TestAdoptImmutableAndBusyBanks()
{
    SECTION("2. Adopt() R2 immutable UEFI MDSS + busy banks + dirty XBL CB72");

    gFake.Reset();
    /* UEFI MDSS active translation on SMR[4] -> CB3 (SCTLR.M == 1). */
    gFake.RawWr32(SmmuSmrOff(4u), kSmmuSmrValid | (0x0402u << 16u) | 0x0820u);
    gFake.RawWr32(SmmuS2crOff(4u), 3u);
    const UINT32 cb3 = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 3u);
    gFake.RawWr32(cb3 + kSmmuCbSctlr, IoSmmuCbFormat::kSctlrStage1Enable);
    gFake.RawWr64(cb3 + kSmmuCbTtbr0, 0x0000000090000000ULL);

    /* Busy bootloader banks below CB72:
     *   CB71: M=0 but TTBR0 != 0 (installed table)
     *   CB70: non-zero VMID in CBAR
     *   CB69: stage-2 CBAR type = 2
     *   CB68: orphan S2CR (SMR[9]=0, S2CR[9]=0x344) */
    const UINT32 cb71 = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 71u);
    gFake.RawWr64(cb71 + kSmmuCbTtbr0, 0x0000000088000000ULL);
    gFake.RawWr32(SmmuCbarOff(70u), 0x00010005u);
    gFake.RawWr32(SmmuCbarOff(69u), 0x00020000u);
    gFake.RawWr32(SmmuS2crOff(9u), 0x00000344u); /* bank 68 (0x44) */

    /* Dirty XBL CB72: CBAR=0, SCTLR=0x1E79471A (M==0, TTBR0==0). */
    const UINT32 cb72 = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 72u);
    gFake.RawWr32(SmmuCbarOff(72u), 0x00000000u);
    gFake.RawWr32(cb72 + kSmmuCbSctlr, 0x1E79471Au);

    gFake.Bind();
    CHECK_STATUS(QcomAppsSmmu::Adopt(), QcomSmmuStatus::Ok);
    CHECK_EQ(gFake.totalWrites, 0u);

    QcomSmmuSmrInfo smr4{};
    QcomSmmuCbInfo cb3Info{}, cb72Info{}, cb71Info{}, cb70Info{}, cb69Info{}, cb68Info{};
    CHECK_STATUS(QcomAppsSmmu::ReadSmrInfo(4u, &smr4), QcomSmmuStatus::Ok);
    CHECK(smr4.valid == TRUE);
    CHECK(smr4.immutable == TRUE);
    CHECK_EQ((UINT32)smr4.owner, (UINT32)QcomSmmuOwner::Bootloader);

    CHECK_STATUS(QcomAppsSmmu::ReadCbInfo(3u, &cb3Info), QcomSmmuStatus::Ok);
    CHECK(cb3Info.immutable == TRUE);
    CHECK_EQ((UINT32)cb3Info.owner, (UINT32)QcomSmmuOwner::Bootloader);
    CHECK_EQ(cb3Info.refCount, 1u);

    CHECK_STATUS(QcomAppsSmmu::ReadCbInfo(71u, &cb71Info), QcomSmmuStatus::Ok);
    CHECK_EQ((UINT32)cb71Info.owner, (UINT32)QcomSmmuOwner::Bootloader);
    CHECK_STATUS(QcomAppsSmmu::ReadCbInfo(70u, &cb70Info), QcomSmmuStatus::Ok);
    CHECK_EQ((UINT32)cb70Info.owner, (UINT32)QcomSmmuOwner::Bootloader);
    CHECK_STATUS(QcomAppsSmmu::ReadCbInfo(69u, &cb69Info), QcomSmmuStatus::Ok);
    CHECK_EQ((UINT32)cb69Info.owner, (UINT32)QcomSmmuOwner::Bootloader);
    CHECK_STATUS(QcomAppsSmmu::ReadCbInfo(68u, &cb68Info), QcomSmmuStatus::Ok);
    CHECK_EQ((UINT32)cb68Info.owner, (UINT32)QcomSmmuOwner::Bootloader);
    CHECK(cb68Info.s2crReferenced == TRUE);

    CHECK_STATUS(QcomAppsSmmu::ReadCbInfo(72u, &cb72Info), QcomSmmuStatus::Ok);
    CHECK(cb72Info.immutable == FALSE);
    CHECK_EQ((UINT32)cb72Info.owner, (UINT32)QcomSmmuOwner::Free);

    /* Any bypass or translate overlapping immutable UEFI MDSS 0x0820/0x0402 must fail with 0 writes. */
    QcomSmmuBypassReq bReq{};
    bReq.owner = QcomSmmuOwner::Usb;
    bReq.streamId = 0x0C22u; /* matches 0x0820/0x0402! */
    QcomSmmuBypassHandle bH{};
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(bReq, &bH), QcomSmmuStatus::StreamConflict);
    CHECK_EQ(bH.conflictSlot, 4u);
    CHECK_EQ(gFake.totalWrites, 0u);

    QcomSmmuTranslateReq tReq{};
    tReq.owner = QcomSmmuOwner::Dpu;
    tReq.streamId = 0x0822u; /* overlaps 0x0820/0x0402! */
    tReq.rootPa = 0x0000000100000000ULL;
    tReq.adoptExistingIfNonTranslating = TRUE; /* MUST refuse because CB3 has M==1! */
    QcomSmmuTranslateHandle tH{};
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(tReq, &tH), QcomSmmuStatus::StreamConflict);
    CHECK_EQ(tH.conflictSlot, 4u);
    CHECK_EQ(gFake.totalWrites, 0u);

    /* First translating domain picks dirty-disabled CB72 (clearing 0x1E79471A first); second skips
     * busy CB71/70/69/68 and lands on CB67! */
    QcomSmmuTranslateReq wReq{};
    wReq.owner = QcomSmmuOwner::Wifi;
    wReq.streamId = 0x1C01u;
    wReq.rootPa = 0x0000000101000000ULL;
    QcomSmmuTranslateHandle wH{};
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(wReq, &wH), QcomSmmuStatus::Ok);
    CHECK_EQ(wH.bank, 72u);
    /* Verify CB72 SCTLR was cleared to 0 as the very first CB write before programming. */
    const INT32 firstSctlrIdx = gFake.FindFirstWrite(cb72 + kSmmuCbSctlr);
    CHECK(firstSctlrIdx >= 0);
    CHECK_EQ(gFake.trace[firstSctlrIdx].val, 0u);

    QcomSmmuTranslateReq vReq{};
    vReq.owner = QcomSmmuOwner::Video;
    vReq.streamId = 0x2100u;
    vReq.streamMask = 0x0400u;
    vReq.rootPa = 0x0000000102000000ULL;
    QcomSmmuTranslateHandle vH{};
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(vReq, &vH), QcomSmmuStatus::Ok);
    CHECK_EQ(vH.bank, 67u); /* skipped busy CB71, CB70, CB69, CB68! */

    /* UEFI MDSS SMR[4] and CB3 had ZERO writes. */
    CHECK_EQ(gFake.CountWritesTo(SmmuSmrOff(4u)), 0u);
    CHECK_EQ(gFake.CountWritesTo(SmmuS2crOff(4u)), 0u);
    CHECK_EQ(gFake.CountWritesInRange(cb3, cb3 + kAppsSmmuPageBytes), 0u);
}

/* ============================================================================================
 * Section 3: Multi-Stream Shared Bypass, SCTLR.M=1 Fallback (D1-2), S2CR-Before-SMR & Detach
 * ============================================================================================ */
VOID TestSharedBypassAndFallback()
{
    SECTION("3. Multi-stream shared bypass, SCTLR.M guard/fallback & DetachBypass");

    /* 3A. Shared bypass bank 73 across USB 0x0000, UFS 0x00E0 (exact firmware release), ADSP 0x1801. */
    gFake.Reset();
    /* Bootloader left stale exact UFS SMR[2]=0x00E0 pointing to dirty non-translating CB5. */
    gFake.RawWr32(SmmuSmrOff(2u), kSmmuSmrValid | 0x00E0u);
    gFake.RawWr32(SmmuS2crOff(2u), 5u);
    gFake.Bind();

    /* USB 0x0000 attaches first, initializes shared bypassBank=73, writes S2CR before SMR. */
    QcomSmmuBypassReq usbReq{};
    usbReq.owner = QcomSmmuOwner::Usb;
    usbReq.streamId = 0x0000u;
    QcomSmmuBypassHandle usbH{};
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(usbReq, &usbH), QcomSmmuStatus::Ok);
    CHECK(usbH.active == TRUE);
    CHECK_EQ(usbH.slot, 0u);
    CHECK_EQ(usbH.bank, 73u);
    CHECK(usbH.wroteBank == TRUE);
    CHECK(usbH.bankWasReady == FALSE);
    CHECK(usbH.reused == FALSE);

    const INT32 s2crIdx = gFake.FindFirstWrite(SmmuS2crOff(usbH.slot));
    const INT32 smrIdx = gFake.FindFirstWrite(SmmuSmrOff(usbH.slot));
    CHECK(s2crIdx >= 0 && smrIdx >= 0 && s2crIdx < smrIdx); /* S2CR strictly before SMR! */

    /* UFS 0x00E0 without allowReleaseFirmwareExact -> StreamConflict. */
    QcomSmmuBypassReq ufsReq{};
    ufsReq.owner = QcomSmmuOwner::Ufs;
    ufsReq.streamId = 0x00E0u;
    ufsReq.dmaBase = 0x80000000ULL;
    ufsReq.dmaBytes = 0x01000000ULL;
    QcomSmmuBypassHandle ufsH{};
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(ufsReq, &ufsH), QcomSmmuStatus::StreamConflict);
    CHECK_EQ(ufsH.conflictSlot, 2u);

    /* UFS with out-of-range DMA (> 36-bit) -> AddressWidth before touching hardware. */
    gFake.ClearTrace();
    ufsReq.allowReleaseFirmwareExact = TRUE;
    ufsReq.dmaBase = (1ULL << 36);
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(ufsReq, &ufsH), QcomSmmuStatus::AddressWidth);
    CHECK_EQ(gFake.totalWrites, 0u);

    /* UFS valid DMA + allowReleaseFirmwareExact -> clears stale SMR[2], reuses bypassBank=73! */
    ufsReq.dmaBase = 0x80000000ULL;
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(ufsReq, &ufsH), QcomSmmuStatus::Ok);
    CHECK_EQ(ufsH.slot, 2u);
    CHECK_EQ(ufsH.bank, 73u);
    CHECK(ufsH.releasedFirmwareExact == TRUE);
    CHECK(ufsH.bankWasReady == TRUE);
    CHECK(ufsH.wroteBank == FALSE);

    /* ADSP 0x1801 (exact mask 0) shares bypassBank=73. */
    QcomSmmuBypassReq adspReq{};
    adspReq.owner = QcomSmmuOwner::Audio;
    adspReq.streamId = 0x1801u;
    adspReq.streamMask = 0x0000u;
    QcomSmmuBypassHandle adspH{};
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(adspReq, &adspH), QcomSmmuStatus::Ok);
    CHECK_EQ(adspH.slot, 1u);
    CHECK_EQ(adspH.bank, 73u);
    CHECK(adspH.bankWasReady == TRUE);
    CHECK_EQ(gFake.RawRd32(SmmuSmrOff(1u)), kSmmuSmrValid | 0x1801u);

    /* Duplicate attach of USB 0x0000 reuses slot 0 and increments refcount. */
    QcomSmmuBypassHandle usbH2{};
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(usbReq, &usbH2), QcomSmmuStatus::Ok);
    CHECK(usbH2.reused == TRUE);
    CHECK_EQ(usbH2.slot, 0u);
    CHECK_EQ(usbH2.bank, 73u);

    QcomSmmuGeometry geom{};
    CHECK_STATUS(QcomAppsSmmu::GetGeometry(&geom), QcomSmmuStatus::Ok);
    CHECK_EQ(geom.bypassRefCount, 4u);

    /* Detaching usbH2 keeps slot 0 live; detaching usbH clears SMR[0] BEFORE S2CR[0] while
     * leaving shared bypassBank=73 completely intact for UFS + ADSP! */
    CHECK_STATUS(QcomAppsSmmu::DetachBypass(&usbH2), QcomSmmuStatus::Ok);
    CHECK((gFake.RawRd32(SmmuSmrOff(0u)) & kSmmuSmrValid) != 0u);

    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::DetachBypass(&usbH), QcomSmmuStatus::Ok);
    const INT32 detSmrIdx = gFake.FindFirstWrite(SmmuSmrOff(0u));
    const INT32 detS2crIdx = gFake.FindFirstWrite(SmmuS2crOff(0u));
    CHECK(detSmrIdx >= 0 && detS2crIdx >= 0 && detSmrIdx < detS2crIdx);
    CHECK_EQ(gFake.RawRd32(SmmuSmrOff(0u)), 0u);
    CHECK_EQ(gFake.RawRd32(SmmuS2crOff(0u)), 0u);

    const UINT32 cb73 = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 73u);
    CHECK_EQ(gFake.CountWritesInRange(cb73, cb73 + kAppsSmmuPageBytes), 0u);
    CHECK_EQ(gFake.RawRd32(cb73 + kSmmuCbSctlr), 0u);
    CHECK_EQ(gFake.RawRd32(SmmuCba2rOff(73u)), 1u);
    CHECK_EQ(gFake.RawRd32(SmmuCbarOff(73u)), IoSmmuCbFormat::kCbarBypass);

    CHECK_STATUS(QcomAppsSmmu::GetGeometry(&geom), QcomSmmuStatus::Ok);
    CHECK_EQ(geom.bypassRefCount, 2u);

    /* Detach remaining UFS + ADSP -> bypassRefCount drops to 0. */
    CHECK_STATUS(QcomAppsSmmu::DetachBypass(&ufsH), QcomSmmuStatus::Ok);
    CHECK_STATUS(QcomAppsSmmu::DetachBypass(&adspH), QcomSmmuStatus::Ok);
    CHECK_STATUS(QcomAppsSmmu::GetGeometry(&geom), QcomSmmuStatus::Ok);
    CHECK_EQ(geom.bypassRefCount, 0u);
    CHECK_STATUS(QcomAppsSmmu::DetachBypass(&adspH), QcomSmmuStatus::InvalidHandle); /* double detach */

    /* 3B. D1-2: SCTLR.M=1 guard refuses busy top bank 73 and falls back downward to bank 72/71! */
    gFake.Reset();
    const UINT32 cb73Off = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 73u);
    const UINT32 cb72Off = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 72u);
    gFake.RawWr32(cb73Off + kSmmuCbSctlr, IoSmmuCbFormat::kSctlrStage1Enable); /* CB73 translating! */
    gFake.Bind();
    CHECK_STATUS(QcomAppsSmmu::GetGeometry(&geom), QcomSmmuStatus::Ok);
    CHECK_EQ(geom.bypassBank, 72u);

    /* Simulate CB72 ALSO becoming translating externally after Adopt()! */
    gFake.RawWr32(cb72Off + kSmmuCbSctlr, 0x61u);
    gFake.ClearTrace();
    QcomSmmuBypassHandle fbH{};
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(usbReq, &fbH), QcomSmmuStatus::Ok);
    CHECK_EQ(fbH.bank, 71u);
    CHECK_EQ(gFake.CountWritesInRange(cb73Off, cb73Off + kAppsSmmuPageBytes), 0u);
    CHECK_EQ(gFake.CountWritesInRange(cb72Off, cb72Off + kAppsSmmuPageBytes), 0u);

    /* All banks translating -> BusyBank with 0 writes. */
    gFake.Reset();
    for (UINT32 b = 0u; b < FakeAppsSmmu::kLiveNumCb; ++b) {
        gFake.RawWr32(SmmuCbPageOff(FakeAppsSmmu::kLivePages, b) + kSmmuCbSctlr, 1u);
    }
    gFake.Bind();
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(usbReq, &fbH), QcomSmmuStatus::BusyBank);
    CHECK_EQ(gFake.totalWrites, 0u);

    /* 3C. keepIfTranslating, ImmutableProtected vs forceQuiescedFirmwareRelease, masked refusal, TZ mask quirk. */
    gFake.Reset();
    /* USB 0x0000 already translating on CB10. */
    gFake.RawWr32(SmmuSmrOff(5u), kSmmuSmrValid | 0x0000u);
    gFake.RawWr32(SmmuS2crOff(5u), 10u);
    gFake.RawWr32(SmmuCbPageOff(FakeAppsSmmu::kLivePages, 10u) + kSmmuCbSctlr, 0x1167u);
    /* UFS 0x00E0 exact bootloader SMR pointing to translating CB11 (immutable!). */
    gFake.RawWr32(SmmuSmrOff(6u), kSmmuSmrValid | 0x00E0u);
    gFake.RawWr32(SmmuS2crOff(6u), 11u);
    const UINT32 cb11 = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 11u);
    gFake.RawWr32(cb11 + kSmmuCbSctlr, 0x1167u);
    /* Masked bootloader SMR 0x0100/0x000F on slot 7. */
    gFake.RawWr32(SmmuSmrOff(7u), kSmmuSmrValid | (0x000Fu << 16u) | 0x0100u);
    gFake.RawWr32(SmmuS2crOff(7u), 12u);
    gFake.Bind();

    usbReq.keepIfTranslating = TRUE;
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(usbReq, &usbH), QcomSmmuStatus::Ok);
    CHECK(usbH.keptFirmware == TRUE);
    CHECK_EQ(usbH.slot, 5u);
    CHECK_EQ(usbH.bank, 10u);
    CHECK_EQ(gFake.totalWrites, 0u);
    CHECK_STATUS(QcomAppsSmmu::DetachBypass(&usbH), QcomSmmuStatus::Ok);
    CHECK_EQ(gFake.totalWrites, 0u);

    /* Immutable exact UFS SMR refused without forceQuiescedFirmwareRelease, allowed with it; CB11 untouched! */
    ufsReq.allowReleaseFirmwareExact = TRUE;
    ufsReq.forceQuiescedFirmwareRelease = FALSE;
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(ufsReq, &ufsH), QcomSmmuStatus::ImmutableProtected);
    CHECK_EQ(gFake.totalWrites, 0u);

    ufsReq.forceQuiescedFirmwareRelease = TRUE;
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(ufsReq, &ufsH), QcomSmmuStatus::Ok);
    CHECK_EQ(ufsH.slot, 6u);
    CHECK_EQ(ufsH.bank, 73u);
    CHECK(ufsH.releasedFirmwareExact == TRUE);
    CHECK_EQ(gFake.CountWritesInRange(cb11, cb11 + kAppsSmmuPageBytes), 0u);
    CHECK_EQ(gFake.RawRd32(cb11 + kSmmuCbSctlr), 0x1167u);

    /* Masked bootloader SMR 0x0100/0x000F is NEVER released even with forceQuiescedFirmwareRelease! */
    QcomSmmuBypassReq maskedHitReq{};
    maskedHitReq.owner = QcomSmmuOwner::Other;
    maskedHitReq.streamId = 0x0105u;
    maskedHitReq.allowReleaseFirmwareExact = TRUE;
    maskedHitReq.forceQuiescedFirmwareRelease = TRUE;
    QcomSmmuBypassHandle maskedHitH{};
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(maskedHitReq, &maskedHitH),
                 QcomSmmuStatus::StreamConflict);
    CHECK_EQ(maskedHitH.conflictSlot, 7u);
    CHECK_EQ(gFake.totalWrites, 0u);

    /* TZ quirk: non-zero mask dropped by hardware -> ReadbackMismatch + clean rollback! */
    gFake.rejectNonZeroSmrMask = TRUE;
    QcomSmmuBypassReq badMaskReq{};
    badMaskReq.owner = QcomSmmuOwner::Audio;
    badMaskReq.streamId = 0x1801u;
    badMaskReq.streamMask = 0x000Fu;
    QcomSmmuBypassHandle badMaskH{};
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(badMaskReq, &badMaskH),
                 QcomSmmuStatus::ReadbackMismatch);
    CHECK_EQ((UINT32)badMaskH.failStage, (UINT32)QcomSmmuFailStage::WriteSmr);
    CHECK_EQ((UINT32)badMaskH.failReg, (UINT32)QcomSmmuCbReg::Smr);
    CHECK_EQ(gFake.RawRd32(SmmuSmrOff(0u)), 0u);
    CHECK_EQ(gFake.RawRd32(SmmuS2crOff(0u)), 0u);

    /* 3D. Live SM8250 UEFI USB0 firmware bypass handoff (slot=5 -> cb=5, refs=2, SCTLR=0x000000e0,
     * CBAR=0x0001f000, CBA2R=0x00000001): keepIfFirmwareBypass preserves boot state with 0 writes,
     * while rejecting any faulting/stage-2/VMID/partial-cover/translating/driver-owned mismatch. */
    gFake.Reset();
    gFake.RawWr32(SmmuSmrOff(5u), kSmmuSmrValid | 0x0000u);
    gFake.RawWr32(SmmuS2crOff(5u), 5u);
    gFake.RawWr32(SmmuSmrOff(6u), kSmmuSmrValid | 0x0001u); /* second Bootloader stream sharing cb5 */
    gFake.RawWr32(SmmuS2crOff(6u), 5u);
    const UINT32 cb5 = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 5u);
    gFake.RawWr32(cb5 + kSmmuCbSctlr, 0x000000E0u);
    gFake.RawWr32(SmmuCbarOff(5u), 0x0001F000u);
    gFake.RawWr32(SmmuCba2rOff(5u), 0x00000001u);
    /* Superset masked bootloader bypass SMR (0x0200/0x000F) on slot 8 -> cb=6. */
    gFake.RawWr32(SmmuSmrOff(8u), kSmmuSmrValid | (0x000Fu << 16u) | 0x0200u);
    gFake.RawWr32(SmmuS2crOff(8u), 6u);
    gFake.RawWr32(SmmuCbPageOff(FakeAppsSmmu::kLivePages, 6u) + kSmmuCbSctlr, 0x000000E0u);
    gFake.RawWr32(SmmuCbarOff(6u), 0x0001F000u);
    gFake.RawWr32(SmmuCba2rOff(6u), 0x00000001u);
    gFake.Bind();

    /* Default (keepIfFirmwareBypass=FALSE) still rejects slot 5 with StreamConflict. */
    QcomSmmuBypassReq usbFwReq{};
    usbFwReq.owner = QcomSmmuOwner::Usb;
    usbFwReq.streamId = 0x0000u;
    usbFwReq.streamMask = 0u;
    usbFwReq.keepIfTranslating = TRUE;
    usbFwReq.keepIfFirmwareBypass = FALSE;
    QcomSmmuBypassHandle usbFwH{};
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(usbFwReq, &usbFwH), QcomSmmuStatus::StreamConflict);
    CHECK_EQ(usbFwH.conflictSlot, 5u);
    CHECK_EQ(usbFwH.conflictSmr, kSmmuSmrValid | 0x0000u);
    CHECK_EQ(usbFwH.conflictS2cr, 5u);
    CHECK_EQ(gFake.totalWrites, 0u);

    /* Opt-in keepIfFirmwareBypass preserves slot 5 -> cb 5 intact with 0 hardware writes. */
    usbFwReq.keepIfFirmwareBypass = TRUE;
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(usbFwReq, &usbFwH), QcomSmmuStatus::Ok);
    CHECK(usbFwH.active == TRUE);
    CHECK_EQ((UINT32)usbFwH.owner, (UINT32)QcomSmmuOwner::Usb);
    CHECK_EQ(usbFwH.slot, 5u);
    CHECK_EQ(usbFwH.bank, 5u);
    CHECK_EQ(usbFwH.streamId, 0x0000u);
    CHECK_EQ(usbFwH.streamMask, 0x0000u);
    CHECK(usbFwH.keptFirmware == TRUE);
    CHECK(usbFwH.bankWasReady == TRUE);
    CHECK(usbFwH.reused == FALSE);
    CHECK(usbFwH.createdSmr == FALSE);
    CHECK(usbFwH.wroteBank == FALSE);
    CHECK_EQ(usbFwH.smr, kSmmuSmrValid | 0x0000u);
    CHECK_EQ(usbFwH.s2cr, 5u);
    CHECK_EQ(gFake.totalWrites, 0u);

    QcomSmmuCbInfo cb5Info{};
    CHECK_STATUS(QcomAppsSmmu::ReadCbInfo(5u, &cb5Info), QcomSmmuStatus::Ok);
    CHECK_EQ((UINT32)cb5Info.owner, (UINT32)QcomSmmuOwner::Bootloader);
    CHECK_EQ(cb5Info.refCount, 2u);
    CHECK_EQ(cb5Info.sctlr, 0x000000E0u);
    CHECK_EQ(cb5Info.cbar, 0x0001F000u);

    /* usb.teardown (DetachBypass) leaves boot state intact (0 writes); usb.reinit re-attaches cleanly. */
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::DetachBypass(&usbFwH), QcomSmmuStatus::Ok);
    CHECK(usbFwH.active == FALSE);
    CHECK_EQ(gFake.totalWrites, 0u);
    CHECK_EQ(gFake.RawRd32(SmmuSmrOff(5u)), kSmmuSmrValid | 0x0000u);
    CHECK_EQ(gFake.RawRd32(SmmuS2crOff(5u)), 5u);
    CHECK_EQ(gFake.RawRd32(cb5 + kSmmuCbSctlr), 0x000000E0u);

    CHECK_STATUS(QcomAppsSmmu::AttachBypass(usbFwReq, &usbFwH), QcomSmmuStatus::Ok);
    CHECK(usbFwH.active == TRUE);
    CHECK(usbFwH.keptFirmware == TRUE);
    CHECK_EQ(usbFwH.slot, 5u);
    CHECK_EQ(usbFwH.bank, 5u);
    CHECK_EQ(gFake.totalWrites, 0u);

    /* Wider masked request (0x0000/0x0003) NOT covered by exact SMR[5] (0x0000/0x0000) -> StreamConflict. */
    QcomSmmuBypassReq widerReq = usbFwReq;
    widerReq.streamMask = 0x0003u;
    QcomSmmuBypassHandle widerH{};
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(widerReq, &widerH), QcomSmmuStatus::StreamConflict);
    CHECK_EQ(widerH.conflictSlot, 5u);
    CHECK_EQ(gFake.totalWrites, 0u);

    /* Superset masked Bootloader bypass SMR[8] (0x0200/0x000F) covers exact (0x0205/0x0000) -> Ok. */
    QcomSmmuBypassReq subReq{};
    subReq.owner = QcomSmmuOwner::Other;
    subReq.streamId = 0x0205u;
    subReq.streamMask = 0x0000u;
    subReq.keepIfFirmwareBypass = TRUE;
    QcomSmmuBypassHandle subH{};
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(subReq, &subH), QcomSmmuStatus::Ok);
    CHECK(subH.keptFirmware == TRUE);
    CHECK(subH.bankWasReady == TRUE);
    CHECK_EQ(subH.slot, 8u);
    CHECK_EQ(subH.bank, 6u);
    CHECK_EQ(gFake.totalWrites, 0u);

    /* Negative safety checks: unsafe CBAR/S2CR/SCTLR or non-Bootloader owner MUST return StreamConflict! */
    const UINT32 badCbars[] = {
        0x00000000u, /* kSmmuCbarTypeS2 (uninitialized / stage-2) */
        0x00020000u, /* kSmmuCbarTypeS1TransS2Fault */
        0x00030000u, /* kSmmuCbarTypeS1TransS2Trans */
        0x00010009u, /* non-zero VMID */
    };
    for (UINT32 bi = 0u; bi < sizeof(badCbars) / sizeof(badCbars[0]); ++bi) {
        gFake.Reset();
        gFake.RawWr32(SmmuSmrOff(5u), kSmmuSmrValid | 0x0000u);
        gFake.RawWr32(SmmuS2crOff(5u), 5u);
        gFake.RawWr32(SmmuCbPageOff(FakeAppsSmmu::kLivePages, 5u) + kSmmuCbSctlr, 0x000000E0u);
        gFake.RawWr32(SmmuCbarOff(5u), badCbars[bi]);
        gFake.Bind();
        QcomSmmuBypassHandle negH{};
        gFake.ClearTrace();
        CHECK_STATUS(QcomAppsSmmu::AttachBypass(usbFwReq, &negH), QcomSmmuStatus::StreamConflict);
        CHECK_EQ(negH.conflictSlot, 5u);
        CHECK_EQ(gFake.totalWrites, 0u);
    }

    /* S2CR TYPE=FAULT -> StreamConflict even with keepIfFirmwareBypass=TRUE. */
    gFake.Reset();
    gFake.RawWr32(SmmuSmrOff(5u), kSmmuSmrValid | 0x0000u);
    gFake.RawWr32(SmmuS2crOff(5u), (kSmmuS2crTypeFault << kSmmuS2crTypeShift) | 5u);
    gFake.RawWr32(SmmuCbarOff(5u), 0x0001F000u);
    gFake.Bind();
    {
        QcomSmmuBypassHandle negH{};
        gFake.ClearTrace();
        CHECK_STATUS(QcomAppsSmmu::AttachBypass(usbFwReq, &negH), QcomSmmuStatus::StreamConflict);
        CHECK_EQ(gFake.totalWrites, 0u);
    }

    /* Translating bank (SCTLR.M=1) with keepIfTranslating=FALSE, keepIfFirmwareBypass=TRUE -> StreamConflict. */
    gFake.Reset();
    gFake.RawWr32(SmmuSmrOff(5u), kSmmuSmrValid | 0x0000u);
    gFake.RawWr32(SmmuS2crOff(5u), 5u);
    gFake.RawWr32(SmmuCbPageOff(FakeAppsSmmu::kLivePages, 5u) + kSmmuCbSctlr, 0x00001167u);
    gFake.RawWr32(SmmuCbarOff(5u), 0x0001F000u);
    gFake.Bind();
    {
        QcomSmmuBypassReq onlyFwBypass = usbFwReq;
        onlyFwBypass.keepIfTranslating = FALSE;
        QcomSmmuBypassHandle negH{};
        gFake.ClearTrace();
        CHECK_STATUS(QcomAppsSmmu::AttachBypass(onlyFwBypass, &negH), QcomSmmuStatus::StreamConflict);
        CHECK_EQ(gFake.totalWrites, 0u);
    }

    /* Driver-owned superset stream (Audio 0x1800/0x000F on bypassBank=73) is NEVER kept as
     * Bootloader firmware bypass even though QcomSmmuStreamCovers() is TRUE. */
    gFake.Reset();
    gFake.Bind();
    {
        QcomSmmuBypassReq drvReq{};
        drvReq.owner = QcomSmmuOwner::Audio;
        drvReq.streamId = 0x1800u;
        drvReq.streamMask = 0x000Fu;
        QcomSmmuBypassHandle drvH{};
        CHECK_STATUS(QcomAppsSmmu::AttachBypass(drvReq, &drvH), QcomSmmuStatus::Ok);

        QcomSmmuBypassReq probeReq{};
        probeReq.owner = QcomSmmuOwner::Other;
        probeReq.streamId = 0x1801u;
        probeReq.streamMask = 0x0000u;
        probeReq.keepIfFirmwareBypass = TRUE;
        QcomSmmuBypassHandle probeH{};
        gFake.ClearTrace();
        CHECK_STATUS(QcomAppsSmmu::AttachBypass(probeReq, &probeH), QcomSmmuStatus::StreamConflict);
        CHECK_EQ(gFake.totalWrites, 0u);
    }
}

/* ============================================================================================
 * Section 4: Translating Domains — WiFi, Video, DPU Cold & DPU Warm Adopt
 * ============================================================================================ */
VOID TestTranslateDomains()
{
    SECTION("4. Translating domains: WiFi, Video, DPU cold & DPU warm adopt");

    /* 4A. WiFi 0x1C01 (with int-008 TBI, int-009 ASIDPNE, CACHE_LOCK clear, ACTLR.CPRE clear). */
    gFake.Reset();
    gFake.RawWr32(kSmmuRegAcr, kSmmuAcrCacheLock);
    gFake.mmu500Int008TbiSet = TRUE;
    gFake.mmu500Int009DropAsidPne = TRUE;
    gFake.Bind();

    QcomSmmuTranslateReq wifiReq{};
    wifiReq.owner = QcomSmmuOwner::Wifi;
    wifiReq.streamId = 0x1C01u;
    wifiReq.rootPa = 0x0000000156B00000ULL;
    wifiReq.asid = 2u;
    wifiReq.clearActlrCpreAfterEnable = TRUE;

    QcomSmmuTranslateHandle wifiH{};
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(wifiReq, &wifiH), QcomSmmuStatus::Ok);
    CHECK(wifiH.active == TRUE);
    CHECK_EQ(wifiH.bank, 72u);
    CHECK_EQ(wifiH.slot, 0u);
    CHECK_EQ(wifiH.asid, 2u);
    CHECK(wifiH.adoptedExisting == FALSE);
    CHECK_EQ(gFake.RawRd32(kSmmuRegAcr) & kSmmuAcrCacheLock, 0u);
    /* Verify both MMU-500 tolerances were recorded. */
    CHECK((wifiH.toleratedMask & IoSmmuCbFormat::kTtbcr2TbiMask) == IoSmmuCbFormat::kTtbcr2TbiMask);
    CHECK((wifiH.toleratedMask & IoSmmuCbFormat::kSctlrAsidPne) == IoSmmuCbFormat::kSctlrAsidPne);
    /* Verify ACTLR.CPRE (BIT(1)) cleared STRICTLY AFTER SCTLR.M=1! */
    const UINT32 cb72 = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 72u);
    CHECK_EQ(wifiH.actlrReadback & kSmmuCbActlrCpre, 0u);
    CHECK_EQ(gFake.RawRd32(cb72 + kSmmuCbActlr) & kSmmuCbActlrCpre, 0u);
    const INT32 sctlrEnIdx = gFake.FindLastWrite(cb72 + kSmmuCbSctlr);
    const INT32 actlrClrIdx = gFake.FindLastWrite(cb72 + kSmmuCbActlr);
    CHECK(sctlrEnIdx >= 0 && actlrClrIdx > sctlrEnIdx);
    /* Verify hi32-before-lo32 write order on 64-bit TTBR0! */
    const INT32 ttbr0HiIdx = gFake.FindFirstWrite(cb72 + kSmmuCbTtbr0 + 4u);
    const INT32 ttbr0LoIdx = gFake.FindFirstWrite(cb72 + kSmmuCbTtbr0);
    CHECK(ttbr0HiIdx >= 0 && ttbr0LoIdx > ttbr0HiIdx);
    CHECK_EQ(gFake.RawRd64(cb72 + kSmmuCbTtbr0), IoSmmuCbFormat::MakeTtbr0(2u, wifiReq.rootPa));
    /* Verify S2CR before SMR! */
    const INT32 wS2crIdx = gFake.FindFirstWrite(SmmuS2crOff(wifiH.slot));
    const INT32 wSmrIdx = gFake.FindFirstWrite(SmmuSmrOff(wifiH.slot));
    CHECK(wS2crIdx >= 0 && wSmrIdx > wS2crIdx);
    CHECK_EQ(wifiH.s2cr, (kSmmuS2crShcfgNsh << kSmmuS2crShcfgShift) | 72u);
    CHECK_EQ(wifiH.smr, kSmmuSmrValid | 0x1C01u);

    /* 4B. Video IRIS2 0x2100/0x0400 with CB_ACTLR=0x103 & auto-assigned unique ASID = bank. */
    gFake.ClearTrace();
    QcomSmmuTranslateReq videoReq{};
    videoReq.owner = QcomSmmuOwner::Video;
    videoReq.streamId = 0x2100u;
    videoReq.streamMask = 0x0400u;
    videoReq.rootPa = 0x0000000160000000ULL;
    videoReq.asid = 0u; /* auto -> bank 71 */
    videoReq.writeActlr = TRUE;
    videoReq.actlr = kSmmuCbActlrQcomDefault; /* 0x103 */
    videoReq.clearActlrCpreAfterEnable = FALSE;

    QcomSmmuTranslateHandle videoH{};
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(videoReq, &videoH), QcomSmmuStatus::Ok);
    CHECK_EQ(videoH.bank, 71u);
    CHECK_EQ(videoH.asid, 71u);
    CHECK_EQ(videoH.slot, 1u);
    CHECK_EQ(videoH.actlrReadback, 0x103u);
    const UINT32 cb71 = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 71u);
    const INT32 vActlrIdx = gFake.FindFirstWrite(cb71 + kSmmuCbActlr);
    const INT32 vSctlrEnIdx = gFake.FindLastWrite(cb71 + kSmmuCbSctlr);
    CHECK(vActlrIdx >= 0 && vActlrIdx < vSctlrEnIdx); /* ACTLR=0x103 written BEFORE SCTLR.M=1! */

    /* Overlapping stream 0x2500/0 collides with Video 0x2100/0x0400! */
    QcomSmmuTranslateReq colReq = videoReq;
    colReq.owner = QcomSmmuOwner::Other;
    colReq.streamId = 0x2500u;
    colReq.streamMask = 0x0000u;
    QcomSmmuTranslateHandle colH{};
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(colReq, &colH), QcomSmmuStatus::StreamConflict);
    CHECK_EQ(colH.conflictSlot, 1u);

    /* 4C. DPU Cold Boot (no existing 0x0820 SMR): ACTLR=0x103, TTBCR2=0x38011, SCTLR=0x61. */
    QcomSmmuTranslateReq dpuReq{};
    dpuReq.owner = QcomSmmuOwner::Dpu;
    dpuReq.streamId = 0x0820u;
    dpuReq.streamMask = 0x0402u;
    dpuReq.rootPa = 0x0000000170000000ULL;
    dpuReq.cbar = IoSmmuCbFormat::kCbarBypass;
    dpuReq.ttbcr2 = IoSmmuCbFormat::kTtbcr2Asid16Ps36; /* 0x00038011 */
    dpuReq.ttbcr = 32u | BIT(23);                      /* T0SZ=32, EPD1=1 */
    dpuReq.mair0 = 0x00000044u;
    dpuReq.sctlr = BIT(0) | BIT(5) | BIT(6);           /* 0x61 = M|CFRE|CFIE */
    dpuReq.writeActlr = TRUE;
    dpuReq.actlr = kSmmuCbActlrQcomDefault;            /* 0x103 */
    dpuReq.s2crShcfg = kSmmuS2crShcfgDefault;
    dpuReq.adoptExistingIfNonTranslating = TRUE;

    QcomSmmuTranslateHandle dpuColdH{};
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(dpuReq, &dpuColdH), QcomSmmuStatus::Ok);
    CHECK(dpuColdH.adoptedExisting == FALSE);
    CHECK_EQ(dpuColdH.bank, 70u);
    CHECK_EQ(dpuColdH.asid, 70u);
    CHECK_EQ(dpuColdH.slot, 2u);
    CHECK_EQ(dpuColdH.actlrReadback, 0x103u);
    const UINT32 cb70 = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 70u);
    CHECK_EQ(gFake.RawRd32(cb70 + kSmmuCbSctlr), 0x61u);
    CHECK_EQ(gFake.RawRd32(SmmuSmrOff(2u)), kSmmuSmrValid | (0x0402u << 16u) | 0x0820u);

    /* Destroy Video & DPU cold domains -> SMR removed before S2CR, banks restored and reusable! */
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::DestroyTranslateDomain(&videoH), QcomSmmuStatus::Ok);
    CHECK(videoH.active == FALSE);
    const INT32 dSmrIdx = gFake.FindFirstWrite(SmmuSmrOff(1u));
    const INT32 dS2crIdx = gFake.FindFirstWrite(SmmuS2crOff(1u));
    CHECK(dSmrIdx >= 0 && dS2crIdx > dSmrIdx);
    CHECK_EQ(gFake.RawRd32(SmmuSmrOff(1u)), 0u);
    CHECK_EQ(gFake.RawRd32(SmmuS2crOff(1u)), 0u);
    CHECK_EQ(gFake.RawRd32(cb71 + kSmmuCbSctlr), 0xE0u); /* prior SCTLR restored */
    CHECK_EQ(gFake.RawRd32(cb71 + kSmmuCbActlr), 0x3u); /* prior ACTLR restored */
    CHECK_STATUS(QcomAppsSmmu::DestroyTranslateDomain(&dpuColdH), QcomSmmuStatus::Ok);

    /* Re-creating Video reclaims slot 1 and bank 71! */
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(videoReq, &videoH), QcomSmmuStatus::Ok);
    CHECK_EQ(videoH.slot, 1u);
    CHECK_EQ(videoH.bank, 71u);
    CHECK_STATUS(QcomAppsSmmu::DestroyTranslateDomain(&videoH), QcomSmmuStatus::Ok);
    CHECK_STATUS(QcomAppsSmmu::DestroyTranslateDomain(&wifiH), QcomSmmuStatus::Ok);

    /* 4D. DPU Warm Boot Adopt (bootloader left SMR[4]=0x0820/0x0402 -> CB3 with CBAR.TYPE=1, M=0). */
    gFake.Reset();
    gFake.RawWr32(SmmuSmrOff(4u), kSmmuSmrValid | (0x0402u << 16u) | 0x0820u);
    gFake.RawWr32(SmmuS2crOff(4u), 3u);
    const UINT32 cb3 = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 3u);
    gFake.RawWr32(SmmuCbarOff(3u), 0x00010000u);
    gFake.RawWr32(cb3 + kSmmuCbSctlr, 0x000000E0u);
    gFake.Bind();

    QcomSmmuTranslateHandle dpuWarmH{};
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(dpuReq, &dpuWarmH), QcomSmmuStatus::Ok);
    CHECK(dpuWarmH.adoptedExisting == TRUE);
    CHECK_EQ(dpuWarmH.slot, 4u);
    CHECK_EQ(dpuWarmH.bank, 3u);
    CHECK_EQ(dpuWarmH.asid, 3u);
    CHECK_EQ(gFake.CountWritesTo(SmmuSmrOff(4u)), 0u);  /* SMR untouched on warm adopt! */
    CHECK_EQ(gFake.CountWritesTo(SmmuS2crOff(4u)), 0u); /* S2CR untouched on warm adopt! */
    CHECK_EQ(gFake.CountWritesTo(SmmuCbarOff(3u)), 0u); /* CBAR untouched on warm adopt! */
    CHECK_EQ(gFake.RawRd32(cb3 + kSmmuCbSctlr), 0x61u);
    CHECK_EQ(gFake.RawRd32(cb3 + kSmmuCbActlr), 0x103u);

    /* Destroy warm-adopted DPU domain restores CB3 to pass-through (SCTLR=0xE0) without clearing SMR[4]! */
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::DestroyTranslateDomain(&dpuWarmH), QcomSmmuStatus::Ok);
    CHECK_EQ(gFake.CountWritesTo(SmmuSmrOff(4u)), 0u);
    CHECK_EQ(gFake.CountWritesTo(SmmuS2crOff(4u)), 0u);
    CHECK_EQ(gFake.RawRd32(cb3 + kSmmuCbSctlr), 0x000000E0u);
    CHECK_EQ(gFake.RawRd32(SmmuSmrOff(4u)), kSmmuSmrValid | (0x0402u << 16u) | 0x0820u);

    /* Guard: warm adopt refuses if existing SMR points to shared bypassBank (73)! */
    gFake.Reset();
    gFake.RawWr32(SmmuSmrOff(4u), kSmmuSmrValid | (0x0402u << 16u) | 0x0820u);
    gFake.RawWr32(SmmuS2crOff(4u), 73u);
    gFake.RawWr32(SmmuCbPageOff(FakeAppsSmmu::kLivePages, 73u) + kSmmuCbSctlr, 0u);
    gFake.RawWr32(SmmuCba2rOff(73u), 1u);
    gFake.RawWr32(SmmuCbarOff(73u), IoSmmuCbFormat::kCbarBypass);
    gFake.Bind();
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(dpuReq, &dpuWarmH),
                 QcomSmmuStatus::StreamConflict);
}

/* ============================================================================================
 * Section 5: Atomic Rollback on Every Simulated Hardware / TZ Refusal
 * ============================================================================================ */
VOID TestAtomicRollback()
{
    SECTION("5. Atomic rollback on register refusal, TLB timeout & route refusal");

    const UINT32 cb72 = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 72u);

    auto setupDirtyCb72 = [&]() {
        gFake.Reset();
        gFake.RawWr32(SmmuCbarOff(72u), 0x00000000u);
        gFake.RawWr32(SmmuCba2rOff(72u), 0x00000000u);
        gFake.RawWr32(cb72 + kSmmuCbSctlr, 0x1E79471Au);
        gFake.RawWr32(cb72 + kSmmuCbMair0, 0x11223344u);
        gFake.RawWr32(cb72 + kSmmuCbActlr, 0x00000003u);
        gFake.Bind();
    };

    auto assertRestoredAndZeroLeak = [&]() {
        CHECK_EQ(gFake.RawRd32(SmmuSmrOff(0u)), 0u);
        CHECK_EQ(gFake.RawRd32(SmmuS2crOff(0u)), 0u);
        CHECK_EQ(gFake.RawRd32(SmmuCbarOff(72u)), 0x00000000u);
        CHECK_EQ(gFake.RawRd32(SmmuCba2rOff(72u)), 0x00000000u);
        CHECK_EQ(gFake.RawRd32(cb72 + kSmmuCbSctlr), 0x1E79471Au);
        CHECK_EQ(gFake.RawRd32(cb72 + kSmmuCbMair0), 0x11223344u);
        CHECK_EQ(gFake.RawRd32(cb72 + kSmmuCbActlr), 0x00000003u);
        QcomSmmuSmrInfo s0{};
        QcomSmmuCbInfo c72{};
        CHECK_STATUS(QcomAppsSmmu::ReadSmrInfo(0u, &s0), QcomSmmuStatus::Ok);
        CHECK(s0.valid == FALSE);
        CHECK_EQ((UINT32)s0.owner, (UINT32)QcomSmmuOwner::Free);
        CHECK_STATUS(QcomAppsSmmu::ReadCbInfo(72u, &c72), QcomSmmuStatus::Ok);
        CHECK_EQ((UINT32)c72.owner, (UINT32)QcomSmmuOwner::Free);
        CHECK_EQ(c72.refCount, 0u);
    };

    QcomSmmuTranslateReq req{};
    req.owner = QcomSmmuOwner::Wifi;
    req.streamId = 0x1C01u;
    req.rootPa = 0x0000000140000000ULL;
    req.asid = 2u;
    req.tlbPollTries = 16u;
    req.clearActlrCpreAfterEnable = TRUE;

    /* 5.1 TTBR0 write refused -> PreEnableVerify rollback. */
    setupDirtyCb72();
    gFake.rejectRegOff = cb72 + kSmmuCbTtbr0 + 4u;
    QcomSmmuTranslateHandle h{};
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(req, &h), QcomSmmuStatus::ReadbackMismatch);
    CHECK_EQ((UINT32)h.failStage, (UINT32)QcomSmmuFailStage::PreEnableVerify);
    CHECK_EQ((UINT32)h.failReg, (UINT32)QcomSmmuCbReg::Ttbr0);
    gFake.rejectRegOff = 0xFFFFFFFFu;
    assertRestoredAndZeroLeak();

    /* 5.2 TTBCR write refused -> PreEnableVerify rollback. */
    setupDirtyCb72();
    gFake.rejectRegOff = cb72 + kSmmuCbTtbcr;
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(req, &h), QcomSmmuStatus::ReadbackMismatch);
    CHECK_EQ((UINT32)h.failStage, (UINT32)QcomSmmuFailStage::PreEnableVerify);
    CHECK_EQ((UINT32)h.failReg, (UINT32)QcomSmmuCbReg::Ttbcr);
    gFake.rejectRegOff = 0xFFFFFFFFu;
    assertRestoredAndZeroLeak();

    /* 5.3 TLBSTATUS stuck -> TlbSyncTimeout rollback. */
    setupDirtyCb72();
    gFake.stallTlbStatus = TRUE;
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(req, &h), QcomSmmuStatus::TlbSyncTimeout);
    CHECK_EQ((UINT32)h.failStage, (UINT32)QcomSmmuFailStage::TlbSync);
    gFake.stallTlbStatus = FALSE;
    assertRestoredAndZeroLeak();

    /* 5.4 Post-enable SCTLR.M bit dropped -> PostEnableVerify rollback. */
    setupDirtyCb72();
    gFake.dropSctlrMOnBank = 72u;
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(req, &h), QcomSmmuStatus::ReadbackMismatch);
    CHECK_EQ((UINT32)h.failStage, (UINT32)QcomSmmuFailStage::PostEnableVerify);
    CHECK_EQ((UINT32)h.failReg, (UINT32)QcomSmmuCbReg::Sctlr);
    gFake.dropSctlrMOnBank = 0xFFFFFFFFu;
    assertRestoredAndZeroLeak();

    /* 5.5 S2CR write refused -> WriteS2cr rollback. */
    setupDirtyCb72();
    gFake.rejectAllS2crWrites = TRUE;
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(req, &h), QcomSmmuStatus::ReadbackMismatch);
    CHECK_EQ((UINT32)h.failStage, (UINT32)QcomSmmuFailStage::WriteS2cr);
    CHECK_EQ((UINT32)h.failReg, (UINT32)QcomSmmuCbReg::S2cr);
    gFake.rejectAllS2crWrites = FALSE;
    assertRestoredAndZeroLeak();

    /* 5.6 SMR write refused -> WriteSmr rollback (clears SMR, restores S2CR + CB72!). */
    setupDirtyCb72();
    gFake.rejectAllSmrWrites = TRUE;
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(req, &h), QcomSmmuStatus::ReadbackMismatch);
    CHECK_EQ((UINT32)h.failStage, (UINT32)QcomSmmuFailStage::WriteSmr);
    CHECK_EQ((UINT32)h.failReg, (UINT32)QcomSmmuCbReg::Smr);
    gFake.rejectAllSmrWrites = FALSE;
    assertRestoredAndZeroLeak();

    /* 5.7 Post-route TLB sync timeout -> rolls back SMR, S2CR AND CB72! */
    setupDirtyCb72();
    gFake.failSecondTlbSync = TRUE;
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(req, &h), QcomSmmuStatus::TlbSyncTimeout);
    CHECK_EQ((UINT32)h.failStage, (UINT32)QcomSmmuFailStage::TlbSync);
    gFake.failSecondTlbSync = FALSE;
    assertRestoredAndZeroLeak();

    /* 5.8 Sticky ACR.CACHE_LOCK -> CacheLock with zero CB/SMR writes. */
    setupDirtyCb72();
    gFake.RawWr32(kSmmuRegAcr, kSmmuAcrCacheLock);
    gFake.stickyCacheLock = TRUE;
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(req, &h), QcomSmmuStatus::CacheLock);
    gFake.stickyCacheLock = FALSE;
    gFake.RawWr32(kSmmuRegAcr, 0u);
    assertRestoredAndZeroLeak();

    /* After all 8 failures, a clean CreateTranslateDomain immediately claims slot 0 & CB72! */
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(req, &h), QcomSmmuStatus::Ok);
    CHECK_EQ(h.slot, 0u);
    CHECK_EQ(h.bank, 72u);
}

/* ============================================================================================
 * Section 6: Localized Per-Bank TLBI (D1-3)
 * ============================================================================================ */
VOID TestLocalizedTlbi()
{
    SECTION("6. Localized per-bank TLBI (InvalidateDomainTlb & InvalidateDomainIova)");

    gFake.Reset();
    gFake.tlbStatusBusyPolls = 3u; /* simulate 3 busy polls before sync drains */
    gFake.Bind();

    QcomSmmuTranslateReq vReq{};
    vReq.owner = QcomSmmuOwner::Video;
    vReq.streamId = 0x2100u;
    vReq.streamMask = 0x0400u;
    vReq.rootPa = 0x0000000180000000ULL;
    vReq.asid = 0x0048u;
    QcomSmmuTranslateHandle vH{};
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(vReq, &vH), QcomSmmuStatus::Ok);
    const UINT32 cb = vH.cbPageOff;

    /* 6.1 InvalidateDomainTlb: CB_S1_TLBIASID(asid) + CB_S1_TLBIALL(0) + CB_TLBSYNC(0), ZERO GR0! */
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::InvalidateDomainTlb(vH), QcomSmmuStatus::Ok);
    CHECK_EQ(gFake.traceCount, 3u);
    CHECK_EQ(gFake.trace[0].off, cb + kSmmuCbS1TlbiAsid);
    CHECK_EQ(gFake.trace[0].val, 0x0048u);
    CHECK_EQ(gFake.trace[1].off, cb + kSmmuCbS1TlbiAll);
    CHECK_EQ(gFake.trace[1].val, 0u);
    CHECK_EQ(gFake.trace[2].off, cb + kSmmuCbTlbSync);
    CHECK_EQ(gFake.trace[2].val, 0u);
    CHECK_EQ(gFake.CountWritesTo(kSmmuRegTlbiAllNsnh), 0u);
    CHECK_EQ(gFake.CountWritesTo(kSmmuRegTlbGSync), 0u);

    /* 6.2 InvalidateDomainIova <= 16 pages, leafOnly=TRUE -> CB_S1_TLBIVAL (hi32 then lo32)! */
    gFake.ClearTrace();
    const UINT64 iova = 0x0000000025800000ULL;
    CHECK_STATUS(QcomAppsSmmu::InvalidateDomainIova(vH, iova, 3u * kPageBytes, TRUE),
                 QcomSmmuStatus::Ok);
    /* 3 pages * 2 (hi32 + lo32) + 1 CB_TLBSYNC = 7 writes. */
    CHECK_EQ(gFake.traceCount, 7u);
    for (UINT32 p = 0u; p < 3u; ++p) {
        const UINT64 expected = ((UINT64)vH.asid << 48u) | ((iova + (UINT64)p * kPageBytes) >> 12u);
        CHECK_EQ(gFake.trace[2u * p].off, cb + kSmmuCbS1TlbiVal + 4u);
        CHECK_EQ(gFake.trace[2u * p].val, (UINT32)(expected >> 32u));
        CHECK_EQ(gFake.trace[2u * p + 1u].off, cb + kSmmuCbS1TlbiVal);
        CHECK_EQ(gFake.trace[2u * p + 1u].val, (UINT32)(expected & 0xFFFFFFFFu));
    }
    CHECK_EQ(gFake.trace[6].off, cb + kSmmuCbTlbSync);
    CHECK_EQ(gFake.CountWritesTo(cb + kSmmuCbS1TlbiVa), 0u);
    CHECK_EQ(gFake.CountWritesTo(cb + kSmmuCbS1TlbiAll), 0u);
    CHECK_EQ(gFake.CountWritesTo(kSmmuRegTlbiAllNsnh), 0u);

    /* 6.3 InvalidateDomainIova <= 16 pages, leafOnly=FALSE -> CB_S1_TLBIVA! */
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::InvalidateDomainIova(vH, iova + 0x300u, kPageBytes, FALSE),
                 QcomSmmuStatus::Ok); /* spans 2 pages: 0x25800000 & 0x25801000 */
    CHECK_EQ(gFake.traceCount, 5u);  /* 2 pages * 2 + 1 sync */
    CHECK_EQ(gFake.trace[0].off, cb + kSmmuCbS1TlbiVa + 4u);
    CHECK_EQ(gFake.trace[1].off, cb + kSmmuCbS1TlbiVa);
    CHECK_EQ(gFake.trace[4].off, cb + kSmmuCbTlbSync);

    /* 6.4 InvalidateDomainIova > 16 pages -> delegates to per-bank InvalidateDomainTlb! */
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::InvalidateDomainIova(vH, iova, 17u * kPageBytes, TRUE),
                 QcomSmmuStatus::Ok);
    CHECK_EQ(gFake.traceCount, 3u);
    CHECK_EQ(gFake.trace[0].off, cb + kSmmuCbS1TlbiAsid);
    CHECK_EQ(gFake.trace[1].off, cb + kSmmuCbS1TlbiAll);
    CHECK_EQ(gFake.trace[2].off, cb + kSmmuCbTlbSync);
    CHECK_EQ(gFake.CountWritesTo(kSmmuRegTlbiAllNsnh), 0u);

    /* 6.5 Invalid arguments & TLB timeout. */
    CHECK_STATUS(QcomAppsSmmu::InvalidateDomainIova(vH, iova, 0u, TRUE), QcomSmmuStatus::Argument);
    CHECK_STATUS(QcomAppsSmmu::InvalidateDomainIova(vH, ~0ULL - 100ULL, 200ULL, TRUE),
                 QcomSmmuStatus::Argument);
    gFake.stallTlbStatus = TRUE;
    vH.tlbPollTries = 8u;
    CHECK_STATUS(QcomAppsSmmu::InvalidateDomainTlb(vH), QcomSmmuStatus::TlbSyncTimeout);
    gFake.stallTlbStatus = FALSE;
}

/* ============================================================================================
 * Section 7: ReadFaultDiag, ClearFault, GetGeometry, ReadSnapshot, FindStream & ReadReg32
 * ============================================================================================ */
VOID TestDiagnosticsAndFaults()
{
    SECTION("7. ReadFaultDiag, ClearFault, GetGeometry, ReadSnapshot, FindStream & ReadReg32");

    gFake.Reset();
    /* One immutable bootloader stream on slot 4 -> CB3. */
    gFake.RawWr32(SmmuSmrOff(4u), kSmmuSmrValid | 0x00C0u);
    gFake.RawWr32(SmmuS2crOff(4u), 3u);
    gFake.RawWr32(SmmuCbPageOff(FakeAppsSmmu::kLivePages, 3u) + kSmmuCbSctlr, 0x1167u);
    gFake.Bind();

    QcomSmmuTranslateReq vReq{};
    vReq.owner = QcomSmmuOwner::Video;
    vReq.streamId = 0x2100u;
    vReq.streamMask = 0x0400u;
    vReq.rootPa = 0x0000000190000000ULL;
    vReq.writeActlr = TRUE;
    vReq.actlr = 0x103u;
    QcomSmmuTranslateHandle vH{};
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(vReq, &vH), QcomSmmuStatus::Ok);

    /* Seed CB fault (MULTI|SS|PTWF|PF|TF = 0xC000040A) + GR0 global fault. */
    const UINT32 cb = vH.cbPageOff;
    gFake.RawWr32(cb + kSmmuCbFsr, 0xC000040Au);
    gFake.RawWr64(cb + kSmmuCbFar, 0x00000000260ED000ULL);
    gFake.RawWr32(cb + kSmmuCbFsynr0, 0x004E0003u);
    gFake.RawWr32(kSmmuRegGfsr, 0x80000002u);
    gFake.RawWr32(kSmmuRegGfsynr0, 0x11110001u);
    gFake.RawWr32(kSmmuRegGfsynr1, 0x22220002u);
    gFake.RawWr32(kSmmuRegGfsynr2, 0x33330003u);

    /* ReadFaultDiag is strictly read-only and captures every register. */
    gFake.ClearTrace();
    QcomSmmuFaultDiag diag{};
    CHECK_STATUS(QcomAppsSmmu::ReadFaultDiag(vH, &diag), QcomSmmuStatus::Ok);
    CHECK_EQ(gFake.totalWrites, 0u);
    CHECK_EQ(diag.bank, vH.bank);
    CHECK_EQ(diag.slot, vH.slot);
    CHECK_EQ(diag.asid, vH.asid);
    CHECK_EQ(diag.cbFsr, 0xC000040Au);
    CHECK_EQ(diag.cbFar, 0x00000000260ED000ULL);
    CHECK_EQ(diag.cbFsynr0, 0x004E0003u);
    CHECK_EQ(diag.cbSctlr, IoSmmuCbFormat::kSctlrStage1Enable);
    CHECK_EQ(diag.cbActlr, 0x103u);
    CHECK_EQ(diag.gr0Gfsr, 0x80000002u);
    CHECK_EQ(diag.gr0Gfsynr0, 0x11110001u);
    CHECK_EQ(diag.gr0Gfsynr1, 0x22220002u);
    CHECK_EQ(diag.gr0Gfsynr2, 0x33330003u);
    CHECK_EQ(diag.smrVal, kSmmuSmrValid | (0x0400u << 16u) | 0x2100u);
    CHECK_EQ(diag.s2crVal, (kSmmuS2crShcfgNsh << kSmmuS2crShcfgShift) | vH.bank);

    /* ClearFault sends RESUME=1 for stalled bit (SS) and W1C clears fault bits. */
    UINT32 priorFsr = 0u;
    CHECK_STATUS(QcomAppsSmmu::ClearFault(vH, &priorFsr), QcomSmmuStatus::Ok);
    CHECK_EQ(priorFsr, 0xC000040Au);
    CHECK_EQ(gFake.RawRd32(cb + kSmmuCbResume), kSmmuCbResumeTerminate);
    CHECK_EQ(gFake.RawRd32(cb + kSmmuCbFsr) & kSmmuCbFsrFaultMask, 0u);

    /* ReadSnapshot (allocated statically to keep stack tidy). */
    static QcomSmmuSnapshot snap;
    CHECK_STATUS(QcomAppsSmmu::ReadSnapshot(&snap), QcomSmmuStatus::Ok);
    CHECK_EQ(snap.geom.numSmr, 87u);
    CHECK_EQ(snap.geom.numCb, 74u);
    CHECK_EQ(snap.validSmrCount, 2u);
    CHECK_EQ(snap.immutableSmrCount, 1u);
    CHECK_EQ(snap.immutableCbCount, 1u);
    CHECK_EQ(snap.gfsr, 0x80000002u);
    CHECK_EQ((UINT32)snap.smrs[4].owner, (UINT32)QcomSmmuOwner::Bootloader);
    CHECK(snap.smrs[4].immutable == TRUE);
    CHECK_EQ((UINT32)snap.smrs[vH.slot].owner, (UINT32)QcomSmmuOwner::Video);
    CHECK_EQ((UINT32)snap.cbs[vH.bank].owner, (UINT32)QcomSmmuOwner::Video);

    /* FindStream hits masked 0x2500 -> Video slot, and misses 0x0999 -> NotFound. */
    QcomSmmuSmrInfo foundSmr{};
    QcomSmmuCbInfo foundCb{};
    CHECK_STATUS(QcomAppsSmmu::FindStream(0x2500u, &foundSmr, &foundCb), QcomSmmuStatus::Ok);
    CHECK_EQ(foundSmr.slot, vH.slot);
    CHECK_EQ(foundCb.bank, vH.bank);
    CHECK_STATUS(QcomAppsSmmu::FindStream(0x0999u, &foundSmr, &foundCb), QcomSmmuStatus::NotFound);

    /* ReadReg32 valid + bounds/alignment rejections. */
    UINT32 regVal = 0u;
    CHECK_STATUS(QcomAppsSmmu::ReadReg32(kSmmuRegIdr0, &regVal), QcomSmmuStatus::Ok);
    CHECK_EQ(regVal, FakeAppsSmmu::kLiveIdr0);
    CHECK_STATUS(QcomAppsSmmu::ReadReg32(kSmmuRegIdr0 + 2u, &regVal), QcomSmmuStatus::Argument);
    CHECK_STATUS(QcomAppsSmmu::ReadReg32(kAppsSmmuSize, &regVal), QcomSmmuStatus::Argument);
    CHECK_STATUS(QcomAppsSmmu::ReadReg32(kSmmuRegIdr0, nullptr), QcomSmmuStatus::Argument);

}

/* ============================================================================================
 * Section 8: Exhaustion, Explicit 64-Bit IO, Stalled Destroy & Pre-Shared Bootloader Bypass
 * ============================================================================================ */
struct Explicit64Tracker {
    FakeAppsSmmu *fake = nullptr;
    UINT32 rd64Calls = 0u;
    UINT32 wr64Calls = 0u;

    static UINT32 Rd32(VOID *ctx, UINT32 off)
    {
        return FakeAppsSmmu::IoRd32(static_cast<Explicit64Tracker *>(ctx)->fake, off);
    }
    static VOID Wr32(VOID *ctx, UINT32 off, UINT32 val)
    {
        FakeAppsSmmu::IoWr32(static_cast<Explicit64Tracker *>(ctx)->fake, off, val);
    }
    static UINT64 Rd64(VOID *ctx, UINT32 off)
    {
        Explicit64Tracker *t = static_cast<Explicit64Tracker *>(ctx);
        ++t->rd64Calls;
        const UINT64 hi = FakeAppsSmmu::IoRd32(t->fake, off + 4u);
        const UINT64 lo = FakeAppsSmmu::IoRd32(t->fake, off);
        return (hi << 32u) | lo;
    }
    static VOID Wr64(VOID *ctx, UINT32 off, UINT64 val)
    {
        Explicit64Tracker *t = static_cast<Explicit64Tracker *>(ctx);
        ++t->wr64Calls;
        t->fake->RecordWrite(off, val, 8u);
        t->fake->RawWr64(off, val);
    }
};

VOID TestExhaustionAndEdgeCases()
{
    SECTION("8. Exhaustion (NoFreeSmr/NoFreeBank), explicit 64-bit IO, stalled destroy & pre-shared bypass");

    /* 8.1 Explicit 64-bit callbacks invoked directly + stalled-fault DestroyTranslateDomain. */
    gFake.Reset();
    Explicit64Tracker t64{};
    t64.fake = &gFake;
    QcomAppsSmmuIo io64{&t64, &Explicit64Tracker::Rd32, &Explicit64Tracker::Wr32,
                        &Explicit64Tracker::Rd64, &Explicit64Tracker::Wr64};
    QcomAppsSmmu::ResetForTest();
    CHECK_STATUS(QcomAppsSmmu::BindHostIo(&io64), QcomSmmuStatus::Ok);

    QcomSmmuTranslateReq req{};
    req.owner = QcomSmmuOwner::Video;
    req.streamId = 0x2100u;
    req.rootPa = 0x00000001A0000000ULL;
    QcomSmmuTranslateHandle h{};
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(req, &h), QcomSmmuStatus::Ok);
    CHECK(t64.rd64Calls > 0u);
    CHECK(t64.wr64Calls >= 2u); /* TTBR0 + TTBR1 */

    const UINT32 beforeIovaWr64 = t64.wr64Calls;
    CHECK_STATUS(QcomAppsSmmu::InvalidateDomainIova(h, 0x25800000ULL, 2u * kPageBytes, TRUE),
                 QcomSmmuStatus::Ok);
    CHECK_EQ(t64.wr64Calls, beforeIovaWr64 + 2u);

    /* Inject stalled fault (SS=1) and destroy: RESUME=1 must fire and FSR fault bits clear! */
    gFake.RawWr32(h.cbPageOff + kSmmuCbFsr, kSmmuCbFsrSs | BIT(1));
    CHECK_STATUS(QcomAppsSmmu::DestroyTranslateDomain(&h), QcomSmmuStatus::Ok);
    CHECK_EQ(gFake.RawRd32(h.cbPageOff + kSmmuCbResume), kSmmuCbResumeTerminate);
    CHECK_EQ(gFake.RawRd32(h.cbPageOff + kSmmuCbFsr) & kSmmuCbFsrFaultMask, 0u);

    /* Inactive / invalid handles rejected cleanly. */
    QcomSmmuFaultDiag diag{};
    CHECK_STATUS(QcomAppsSmmu::InvalidateDomainTlb(h), QcomSmmuStatus::InvalidHandle);
    CHECK_STATUS(QcomAppsSmmu::InvalidateDomainIova(h, 0x1000u, 0x1000u),
                 QcomSmmuStatus::InvalidHandle);
    CHECK_STATUS(QcomAppsSmmu::ReadFaultDiag(h, &diag), QcomSmmuStatus::InvalidHandle);
    CHECK_STATUS(QcomAppsSmmu::ClearFault(h), QcomSmmuStatus::InvalidHandle);
    CHECK_STATUS(QcomAppsSmmu::DestroyTranslateDomain(&h), QcomSmmuStatus::InvalidHandle);

    /* 8.2 SMR exhaustion -> NoFreeSmr with 0 writes. */
    gFake.Reset();
    for (UINT32 i = 0u; i < FakeAppsSmmu::kLiveNumSmr; ++i) {
        gFake.RawWr32(SmmuSmrOff(i), kSmmuSmrValid | (0x3000u + i));
        gFake.RawWr32(SmmuS2crOff(i), 0u);
    }
    gFake.Bind();
    gFake.ClearTrace();
    QcomSmmuBypassReq bReq{};
    bReq.owner = QcomSmmuOwner::Usb;
    bReq.streamId = 0x0000u;
    QcomSmmuBypassHandle bH{};
    CHECK_STATUS(QcomAppsSmmu::AttachBypass(bReq, &bH), QcomSmmuStatus::NoFreeSmr);
    CHECK_EQ(gFake.totalWrites, 0u);
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(req, &h), QcomSmmuStatus::NoFreeSmr);
    CHECK_EQ(gFake.totalWrites, 0u);

    /* 8.3 CB exhaustion (every bank except bypassBank=73 busy) -> NoFreeBank with 0 writes. */
    gFake.Reset();
    for (UINT32 b = 0u; b < FakeAppsSmmu::kLiveNumCb - 1u; ++b) {
        gFake.RawWr64(SmmuCbPageOff(FakeAppsSmmu::kLivePages, b) + kSmmuCbTtbr0,
                      0x0000000090000000ULL + ((UINT64)b << 12u));
    }
    gFake.Bind();
    gFake.ClearTrace();
    CHECK_STATUS(QcomAppsSmmu::CreateTranslateDomain(req, &h), QcomSmmuStatus::NoFreeBank);
    CHECK_EQ(gFake.totalWrites, 0u);

    /* 8.4 Bootloader pre-shared clean bypass bank 73: Adopt() tracks refCount=1; USB attaches
     * (refCount=2) and detaches (refCount=1), leaving bank 73 and bootloader SMR untouched! */
    gFake.Reset();
    const UINT32 cb73 = SmmuCbPageOff(FakeAppsSmmu::kLivePages, 73u);
    gFake.RawWr32(cb73 + kSmmuCbSctlr, 0u);
    gFake.RawWr32(SmmuCba2rOff(73u), 1u);
    gFake.RawWr32(SmmuCbarOff(73u), IoSmmuCbFormat::kCbarBypass);
    gFake.RawWr32(SmmuSmrOff(10u), kSmmuSmrValid | 0x0056u);
    gFake.RawWr32(SmmuS2crOff(10u), 73u);
    gFake.Bind();

    QcomSmmuGeometry geom{};
    CHECK_STATUS(QcomAppsSmmu::GetGeometry(&geom), QcomSmmuStatus::Ok);
    CHECK_EQ(geom.bypassBank, 73u);
    CHECK_EQ(geom.bypassRefCount, 1u);

    CHECK_STATUS(QcomAppsSmmu::AttachBypass(bReq, &bH), QcomSmmuStatus::Ok);
    CHECK(bH.bankWasReady == TRUE);
    CHECK(bH.wroteBank == FALSE);
    CHECK_STATUS(QcomAppsSmmu::GetGeometry(&geom), QcomSmmuStatus::Ok);
    CHECK_EQ(geom.bypassRefCount, 2u);

    CHECK_STATUS(QcomAppsSmmu::DetachBypass(&bH), QcomSmmuStatus::Ok);
    CHECK_STATUS(QcomAppsSmmu::GetGeometry(&geom), QcomSmmuStatus::Ok);
    CHECK_EQ(geom.bypassRefCount, 1u);
    CHECK_EQ(gFake.RawRd32(cb73 + kSmmuCbSctlr), 0u);
    CHECK_EQ(gFake.RawRd32(SmmuCba2rOff(73u)), 1u);
    CHECK_EQ(gFake.RawRd32(SmmuCbarOff(73u)), IoSmmuCbFormat::kCbarBypass);
    CHECK_EQ(gFake.RawRd32(SmmuSmrOff(10u)), kSmmuSmrValid | 0x0056u);

    /* 8.5 Bootloader references bank 73 in non-bypass state -> Adopt() skips 73, picks 72! */
    gFake.Reset();
    gFake.RawWr32(SmmuSmrOff(10u), kSmmuSmrValid | 0x0056u);
    gFake.RawWr32(SmmuS2crOff(10u), 73u);
    gFake.RawWr32(cb73 + kSmmuCbSctlr, 0x000000E0u); /* non-zero SCTLR, not clean bypass */
    gFake.Bind();
    CHECK_STATUS(QcomAppsSmmu::GetGeometry(&geom), QcomSmmuStatus::Ok);
    CHECK_EQ(geom.bypassBank, 72u);
    CHECK_EQ(geom.bypassRefCount, 0u);
}

} /* namespace */

int main()
{
    TestPureHelpersAndGeometry();
    TestAdoptImmutableAndBusyBanks();
    TestSharedBypassAndFallback();
    TestTranslateDomains();
    TestAtomicRollback();
    TestLocalizedTlbi();
    TestDiagnosticsAndFaults();
    TestExhaustionAndEdgeCases();
    /* Suite-wide D1-3 invariant: ZERO global GR0_TLBIALLNSNH / GR0_TLBGSYNC writes ever issued! */
    CHECK_EQ(gGlobalTlbiWritesAcrossSuite, 0ull);

    QcomAppsSmmu::ResetForTest();
    if (gFailures != 0) {
        std::printf("FAIL: apps_smmu_test %d failure(s) out of %d checks\n", gFailures, gChecks);
        return 1;
    }
    std::printf("PASS: apps_smmu_test (%d checks)\n", gChecks);
    return 0;
}

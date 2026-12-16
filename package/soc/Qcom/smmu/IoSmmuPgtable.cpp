/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Implementation of ARMv8 4 KiB 3-level LPAE Stage-1 page-table engine and read-budgeted
 * physical graph auditor (package/soc/Qcom/smmu/IoSmmuPgtable.cpp).
 *
 * Zero IOKit, zero MMIO, zero DebugUtil, zero STL, zero libc header dependencies,
 * zero static constructors (__mod_init_func = 0 slots, no __GLOBAL__sub_I_*).
 */
#include "IoSmmuPgtable.h"

namespace dagu_qcom {

namespace {

inline BOOL ValidInputBits(UINT32 bits)
{
    return (bits >= 32u && bits <= 39u) ? TRUE : FALSE;
}

inline BOOL ValidOutputBits(UINT32 bits)
{
    return (bits == 32u || bits == 36u || bits == 40u ||
            bits == 42u || bits == 44u || bits == 48u)
               ? TRUE
               : FALSE;
}

inline UINT64 LimitForBits(UINT32 bits)
{
    return (UINT64)1ull << bits;
}

inline BOOL RangesOverlap(UINT64 aBase, UINT64 aBytes, UINT64 bBase, UINT64 bBytes)
{
    if (aBytes == 0ull || bBytes == 0ull) return FALSE;
    const UINT64 aEnd = aBase + (aBytes - 1ull);
    const UINT64 bEnd = bBase + (bBytes - 1ull);
    if (aEnd < aBase || bEnd < bBase) return TRUE;
    return (aBase <= bEnd && bBase <= aEnd) ? TRUE : FALSE;
}

inline BOOL RangeWithinLimit(UINT64 base, UINT64 bytes, UINT64 limit)
{
    if (bytes == 0ull) return FALSE;
    if (base >= limit) return FALSE;
    return (bytes <= limit - base) ? TRUE : FALSE;
}

VOID ZeroU64(UINT64 *dst, UINT32 count)
{
    for (UINT32 i = 0; i < count; ++i) dst[i] = 0ull;
}

VOID CopyU64(UINT64 *dst, const UINT64 *src, UINT32 count)
{
    for (UINT32 i = 0; i < count; ++i) dst[i] = src[i];
}

VOID ZeroSlots(IoSmmuSlot *dst, UINT32 count)
{
    for (UINT32 i = 0; i < count; ++i) dst[i] = IoSmmuSlot{};
}

VOID CopySlots(IoSmmuSlot *dst, const IoSmmuSlot *src, UINT32 count)
{
    for (UINT32 i = 0; i < count; ++i) dst[i] = src[i];
}

struct AuditState {
    const IoSmmuAuditConfig *cfg;
    IoSmmuReadPageFn readPage;
    VOID *ctx;
    IoSmmuAuditReport *report;
    UINT64 outputLimit;
    UINT64 *l1Buf;
    UINT64 *l2Buf;
    UINT64 *l3Buf;
    UINT64 *visitedPas;
    UINT32 visitedCap;
    UINT32 visitedCount;
    UINT32 l2VisitedEnd; /* visitedPas[0] = rootPa, [1..l2VisitedEnd) = L2 tables */
};

IoSmmuStatus AuditFail(AuditState *st, IoSmmuStatus status, UINT32 level, UINT64 va, UINT64 desc)
{
    st->report->status = status;
    st->report->offendingLevel = level;
    st->report->offendingVa = va;
    st->report->offendingDesc = desc;
    return status;
}

BOOL AuditOverlapsPool(const AuditState *st, UINT64 pa, UINT64 bytes)
{
    for (UINT32 i = 0; i < st->cfg->poolRangeCount; ++i) {
        if (RangesOverlap(pa, bytes, st->cfg->poolRanges[i].base, st->cfg->poolRanges[i].bytes)) {
            return TRUE;
        }
    }
    return FALSE;
}

BOOL AuditOverlapsVisited(const AuditState *st, UINT64 pa, UINT64 bytes)
{
    for (UINT32 i = 0; i < st->visitedCount; ++i) {
        if (RangesOverlap(pa, bytes, st->visitedPas[i], kPageBytes)) {
            return TRUE;
        }
    }
    return FALSE;
}

BOOL AuditVisitedContains(const AuditState *st, UINT64 pa, UINT32 begin, UINT32 end)
{
    for (UINT32 i = begin; i < end; ++i) {
        if (st->visitedPas[i] == pa) return TRUE;
    }
    return FALSE;
}

IoSmmuStatus AuditRecordVisited(AuditState *st, UINT64 pa, UINT32 level, UINT64 va, UINT64 desc)
{
    if (st->visitedCount >= st->visitedCap) {
        return AuditFail(st, IoSmmuStatus::BudgetExceeded, level, va, desc);
    }
    st->visitedPas[st->visitedCount++] = pa;
    return IoSmmuStatus::Ok;
}

IoSmmuStatus AuditReadPage(AuditState *st, UINT64 pa, UINT32 level, UINT64 va, UINT64 desc,
                           UINT64 *outBuf)
{
    if (st->report->tablesRead >= st->cfg->maxTableReads) {
        return AuditFail(st, IoSmmuStatus::BudgetExceeded, level, va, desc);
    }
    ++st->report->tablesRead;
    if (!st->readPage(st->ctx, pa, outBuf)) {
        return AuditFail(st, IoSmmuStatus::IoError, level, va, desc);
    }
    return IoSmmuStatus::Ok;
}

IoSmmuStatus RunAuditCore(AuditState *st)
{
    const IoSmmuAuditConfig &cfg = *st->cfg;
    const UINT32 l1Limit = L1EntriesForInputBits(cfg.inputBits);

    /* Record root L1 table and read it (costs 1 table read from budget). */
    IoSmmuStatus r = AuditRecordVisited(st, cfg.rootPa, 1u, 0ull, cfg.rootPa);
    if (r != IoSmmuStatus::Ok) return r;

    r = AuditReadPage(st, cfg.rootPa, 1u, 0ull, cfg.rootPa, st->l1Buf);
    if (r != IoSmmuStatus::Ok) return r;

    /* Pass L1-A: validate every L1 entry and register all child L2 table PAs first so any
     * L1/L2/L3 leaf aliasing another L2 table is caught regardless of traversal order. */
    for (UINT32 i1 = 0; i1 < kEntriesPerTable; ++i1) {
        const UINT64 d1 = st->l1Buf[i1];
        const UINT64 va1 = (UINT64)i1 << kL1Shift;
        if (d1 == 0ull) continue;
        if (i1 >= l1Limit) {
            return AuditFail(st, IoSmmuStatus::InvalidDesc, 1u, va1, d1);
        }
        const UINT64 type = d1 & kDescTypeMask;
        if (type == 0ull || type == 2ull) {
            return AuditFail(st, IoSmmuStatus::InvalidDesc, 1u, va1, d1);
        }
        if (type == kDescTypeBlock) {
            if (!cfg.allowBlocks1G) {
                return AuditFail(st, IoSmmuStatus::InvalidDesc, 1u, va1, d1);
            }
            if ((d1 & kDescReservedHiMask) != 0ull) {
                return AuditFail(st, IoSmmuStatus::OutputRange, 1u, va1, d1);
            }
            if ((d1 & (kL1SpanBytes - 1ull) & ~kPageMask) != 0ull) {
                return AuditFail(st, IoSmmuStatus::BadAlignment, 1u, va1, d1);
            }
            const UINT64 pa = d1 & kL1BlockPaMask;
            if (!RangeWithinLimit(pa, kL1SpanBytes, st->outputLimit)) {
                return AuditFail(st, IoSmmuStatus::OutputRange, 1u, va1, d1);
            }
            if (AuditOverlapsPool(st, pa, kL1SpanBytes)) {
                return AuditFail(st, IoSmmuStatus::TableAlias, 1u, va1, d1);
            }
            ++st->report->blocks1G;
            continue;
        }
        /* type == kDescTypeTable (0b11): L1 -> L2 table descriptor. */
        if ((d1 & kLeafLowerAttrMask) != 0ull) {
            return AuditFail(st, IoSmmuStatus::BadAlignment, 1u, va1, d1);
        }
        if ((d1 & kDescReservedHiMask) != 0ull) {
            return AuditFail(st, IoSmmuStatus::OutputRange, 1u, va1, d1);
        }
        const UINT64 l2Pa = d1 & kPaMask;
        if (l2Pa == 0ull) {
            return AuditFail(st, IoSmmuStatus::BadAlignment, 1u, va1, d1);
        }
        if (!RangeWithinLimit(l2Pa, kPageBytes, st->outputLimit)) {
            return AuditFail(st, IoSmmuStatus::OutputRange, 1u, va1, d1);
        }
        if (l2Pa == cfg.rootPa) {
            return AuditFail(st, IoSmmuStatus::CycleDetected, 1u, va1, d1);
        }
        if (AuditVisitedContains(st, l2Pa, 1u, st->visitedCount)) {
            return AuditFail(st, IoSmmuStatus::TableAlias, 1u, va1, d1);
        }
        r = AuditRecordVisited(st, l2Pa, 1u, va1, d1);
        if (r != IoSmmuStatus::Ok) return r;
    }
    st->l2VisitedEnd = st->visitedCount;

    /* If 1 GiB L1 blocks were allowed, verify none alias any discovered L1/L2 table page. */
    if (st->report->blocks1G > 0ull) {
        for (UINT32 i1 = 0; i1 < l1Limit; ++i1) {
            const UINT64 d1 = st->l1Buf[i1];
            if (!IsBlockDesc(d1)) continue;
            const UINT64 pa = d1 & kL1BlockPaMask;
            if (AuditOverlapsVisited(st, pa, kL1SpanBytes)) {
                return AuditFail(st, IoSmmuStatus::TableAlias, 1u, (UINT64)i1 << kL1Shift, d1);
            }
        }
    }

    /* Pass L2 -> L3 walk for each non-skipped valid L1 table descriptor. */
    for (UINT32 i1 = 0; i1 < l1Limit; ++i1) {
        const UINT64 d1 = st->l1Buf[i1];
        if (!IsTableDesc(d1)) continue;
        if (i1 < 64u && (cfg.skipL1Mask & (1ull << i1)) != 0ull) continue;

        const UINT64 va1 = (UINT64)i1 << kL1Shift;
        const UINT64 l2Pa = d1 & kPaMask;
        r = AuditReadPage(st, l2Pa, 2u, va1, d1, st->l2Buf);
        if (r != IoSmmuStatus::Ok) return r;
        ++st->report->l2Tables;

        /* Sub-pass B1: validate all 512 L2 entries and register every child L3 PA before
         * checking 2 MiB blocks or reading L3 pages. */
        for (UINT32 i2 = 0; i2 < kEntriesPerTable; ++i2) {
            const UINT64 d2 = st->l2Buf[i2];
            const UINT64 va2 = va1 | ((UINT64)i2 << kBlockShift);
            if (d2 == 0ull) continue;
            const UINT64 type2 = d2 & kDescTypeMask;
            if (type2 == 0ull || type2 == 2ull) {
                return AuditFail(st, IoSmmuStatus::InvalidDesc, 2u, va2, d2);
            }
            if (type2 == kDescTypeBlock) {
                if (!cfg.allowBlocks2M) {
                    return AuditFail(st, IoSmmuStatus::InvalidDesc, 2u, va2, d2);
                }
                if ((d2 & kDescReservedHiMask) != 0ull) {
                    return AuditFail(st, IoSmmuStatus::OutputRange, 2u, va2, d2);
                }
                /* Bits [20:12] must be zero for a 2 MiB block output address. */
                if ((d2 & kBlockMask & ~kPageMask) != 0ull) {
                    return AuditFail(st, IoSmmuStatus::BadAlignment, 2u, va2, d2);
                }
                const UINT64 blockPa = d2 & kBlockPaMask;
                if (!RangeWithinLimit(blockPa, kBlockBytes, st->outputLimit)) {
                    return AuditFail(st, IoSmmuStatus::OutputRange, 2u, va2, d2);
                }
                if (AuditOverlapsPool(st, blockPa, kBlockBytes)) {
                    return AuditFail(st, IoSmmuStatus::TableAlias, 2u, va2, d2);
                }
                ++st->report->blocks2M;
                continue;
            }
            /* type2 == kDescTypeTable (0b11): L2 -> L3 table descriptor. */
            if ((d2 & kLeafLowerAttrMask) != 0ull) {
                return AuditFail(st, IoSmmuStatus::BadAlignment, 2u, va2, d2);
            }
            if ((d2 & kDescReservedHiMask) != 0ull) {
                return AuditFail(st, IoSmmuStatus::OutputRange, 2u, va2, d2);
            }
            const UINT64 l3Pa = d2 & kPaMask;
            if (l3Pa == 0ull) {
                return AuditFail(st, IoSmmuStatus::BadAlignment, 2u, va2, d2);
            }
            if (!RangeWithinLimit(l3Pa, kPageBytes, st->outputLimit)) {
                return AuditFail(st, IoSmmuStatus::OutputRange, 2u, va2, d2);
            }
            /* Pointing back to root L1 or any L2 table is a cycle. */
            if (l3Pa == cfg.rootPa || l3Pa == l2Pa ||
                AuditVisitedContains(st, l3Pa, 0u, st->l2VisitedEnd)) {
                return AuditFail(st, IoSmmuStatus::CycleDetected, 2u, va2, d2);
            }
            /* Pointing to an already-visited L3 table is a duplicate table alias. */
            if (AuditVisitedContains(st, l3Pa, st->l2VisitedEnd, st->visitedCount)) {
                return AuditFail(st, IoSmmuStatus::TableAlias, 2u, va2, d2);
            }
            r = AuditRecordVisited(st, l3Pa, 2u, va2, d2);
            if (r != IoSmmuStatus::Ok) return r;

            /* If 1 GiB L1 blocks exist, ensure this new L3 table is not aliased by one. */
            if (st->report->blocks1G > 0ull) {
                for (UINT32 j1 = 0; j1 < l1Limit; ++j1) {
                    const UINT64 jd1 = st->l1Buf[j1];
                    if (!IsBlockDesc(jd1)) continue;
                    if (RangesOverlap(jd1 & kL1BlockPaMask, kL1SpanBytes, l3Pa, kPageBytes)) {
                        return AuditFail(st, IoSmmuStatus::TableAlias, 1u, (UINT64)j1 << kL1Shift,
                                         jd1);
                    }
                }
            }
        }

        /* Sub-pass B2: check L2 2 MiB blocks against all known table pages, and walk every L3. */
        for (UINT32 i2 = 0; i2 < kEntriesPerTable; ++i2) {
            const UINT64 d2 = st->l2Buf[i2];
            const UINT64 va2 = va1 | ((UINT64)i2 << kBlockShift);
            if (IsBlockDesc(d2)) {
                const UINT64 blockPa = d2 & kBlockPaMask;
                if (AuditOverlapsVisited(st, blockPa, kBlockBytes)) {
                    return AuditFail(st, IoSmmuStatus::TableAlias, 2u, va2, d2);
                }
                continue;
            }
            if (!IsTableDesc(d2)) continue;

            const UINT64 l3Pa = d2 & kPaMask;
            r = AuditReadPage(st, l3Pa, 3u, va2, d2, st->l3Buf);
            if (r != IoSmmuStatus::Ok) return r;
            ++st->report->l3Tables;

            for (UINT32 i3 = 0; i3 < kEntriesPerTable; ++i3) {
                const UINT64 d3 = st->l3Buf[i3];
                const UINT64 va3 = va2 | ((UINT64)i3 << kPageShift);
                if (d3 == 0ull) continue;
                /* At Level 3, ONLY 0b11 (4 KiB page) is legal. 0b01 is architectural reserved,
                 * 0b10 and non-zero 0b00 are invalid. */
                if ((d3 & kDescTypeMask) != kDescTypePage) {
                    return AuditFail(st, IoSmmuStatus::InvalidDesc, 3u, va3, d3);
                }
                if ((d3 & kDescReservedHiMask) != 0ull) {
                    return AuditFail(st, IoSmmuStatus::OutputRange, 3u, va3, d3);
                }
                const UINT64 leafPa = d3 & kPaMask;
                if (!RangeWithinLimit(leafPa, kPageBytes, st->outputLimit)) {
                    return AuditFail(st, IoSmmuStatus::OutputRange, 3u, va3, d3);
                }
                if (AuditOverlapsPool(st, leafPa, kPageBytes) ||
                    AuditOverlapsVisited(st, leafPa, kPageBytes)) {
                    return AuditFail(st, IoSmmuStatus::TableAlias, 3u, va3, d3);
                }
                ++st->report->pages4K;
            }
        }
    }

    st->report->status = IoSmmuStatus::Ok;
    return IoSmmuStatus::Ok;
}

} /* namespace */

/* ============================================================================================
 * Status Strings
 * ============================================================================================ */
const CHAR8 *IoSmmuStatusName(IoSmmuStatus status)
{
    switch (status) {
    case IoSmmuStatus::Ok: return "Ok";
    case IoSmmuStatus::Argument: return "Argument";
    case IoSmmuStatus::NotAllocated: return "NotAllocated";
    case IoSmmuStatus::OutOfMemory: return "OutOfMemory";
    case IoSmmuStatus::SlotFull: return "SlotFull";
    case IoSmmuStatus::SharedProtected: return "SharedProtected";
    case IoSmmuStatus::PoolOverlap: return "PoolOverlap";
    case IoSmmuStatus::AddressRange: return "AddressRange";
    case IoSmmuStatus::Poisoned: return "Poisoned";
    case IoSmmuStatus::IoError: return "IoError";
    case IoSmmuStatus::BudgetExceeded: return "BudgetExceeded";
    case IoSmmuStatus::BadAlignment: return "BadAlignment";
    case IoSmmuStatus::OutputRange: return "OutputRange";
    case IoSmmuStatus::CycleDetected: return "CycleDetected";
    case IoSmmuStatus::TableAlias: return "TableAlias";
    case IoSmmuStatus::InvalidDesc: return "InvalidDesc";
    }
    return "Unknown";
}

/* ============================================================================================
 * Read-Budgeted Physical Page-Table Graph Auditor
 * ============================================================================================ */
IoSmmuStatus IoSmmuAudit(const IoSmmuAuditConfig &cfg, IoSmmuReadPageFn readPage, VOID *ctx,
                         IoSmmuAuditReport *outReport)
{
    if (!outReport) return IoSmmuStatus::Argument;
    *outReport = IoSmmuAuditReport{};

    if (!readPage || !ValidInputBits(cfg.inputBits) || !ValidOutputBits(cfg.outputBits)) {
        outReport->status = IoSmmuStatus::Argument;
        return IoSmmuStatus::Argument;
    }
    if (cfg.poolRangeCount > 0u && !cfg.poolRanges) {
        outReport->status = IoSmmuStatus::Argument;
        return IoSmmuStatus::Argument;
    }
    for (UINT32 i = 0; i < cfg.poolRangeCount; ++i) {
        const IoSmmuPhysRange &pr = cfg.poolRanges[i];
        if (pr.bytes == 0ull || (pr.base + (pr.bytes - 1ull)) < pr.base) {
            outReport->status = IoSmmuStatus::Argument;
            return IoSmmuStatus::Argument;
        }
        if (((pr.base | pr.bytes) & kPageMask) != 0ull) {
            outReport->status = IoSmmuStatus::BadAlignment;
            outReport->offendingDesc = pr.base;
            return IoSmmuStatus::BadAlignment;
        }
    }

    const UINT64 outputLimit = LimitForBits(cfg.outputBits);
    if (cfg.rootPa == 0ull) {
        outReport->status = IoSmmuStatus::Argument;
        return IoSmmuStatus::Argument;
    }
    if ((cfg.rootPa & kPageMask) != 0ull) {
        outReport->status = IoSmmuStatus::BadAlignment;
        outReport->offendingDesc = cfg.rootPa;
        return IoSmmuStatus::BadAlignment;
    }
    if (!RangeWithinLimit(cfg.rootPa, kPageBytes, outputLimit)) {
        outReport->status = IoSmmuStatus::OutputRange;
        outReport->offendingDesc = cfg.rootPa;
        return IoSmmuStatus::OutputRange;
    }
    if (cfg.maxTableReads == 0u) {
        outReport->status = IoSmmuStatus::BudgetExceeded;
        outReport->offendingDesc = cfg.rootPa;
        return IoSmmuStatus::BudgetExceeded;
    }

    AuditState st{};
    st.cfg = &cfg;
    st.readPage = readPage;
    st.ctx = ctx;
    st.report = outReport;
    st.outputLimit = outputLimit;

    if (cfg.scratch) {
        st.l1Buf = cfg.scratch->l1;
        st.l2Buf = cfg.scratch->l2;
        st.l3Buf = cfg.scratch->l3;
        if (cfg.scratch->visitedPas && cfg.scratch->visitedCap > 0u) {
            st.visitedPas = cfg.scratch->visitedPas;
            st.visitedCap = cfg.scratch->visitedCap;
        } else {
            st.visitedPas = cfg.scratch->inlineVisited;
            st.visitedCap = IoSmmuAuditScratch::kInlineVisitedCap;
        }
        return RunAuditCore(&st);
    }

    /* Fallback when caller did not provide scratch: keep kernel stack bounded (<= 13 KiB),
     * while host tests get a full 1280-entry visited array out of the box. */
#if defined(KERNEL)
    constexpr UINT32 kStackVisitedCap = 128u;
#else
    constexpr UINT32 kStackVisitedCap = IoSmmuAuditScratch::kInlineVisitedCap;
#endif
    UINT64 l1Stack[kEntriesPerTable];
    UINT64 l2Stack[kEntriesPerTable];
    UINT64 l3Stack[kEntriesPerTable];
    UINT64 visitedStack[kStackVisitedCap];
    st.l1Buf = l1Stack;
    st.l2Buf = l2Stack;
    st.l3Buf = l3Stack;
    st.visitedPas = visitedStack;
    st.visitedCap = kStackVisitedCap;
    return RunAuditCore(&st);
}

/* ============================================================================================
 * IoSmmuPgtable Engine Implementation
 * ============================================================================================ */

VOID IoSmmuPgtable::DefaultBarrier()
{
#if (defined(KERNEL) || defined(DAGU_GPU_KERNEL)) && (defined(__aarch64__) || defined(__arm64__))
    __asm__ __volatile__("dsb ishst" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

IoSmmuStatus IoSmmuPgtable::Configure(const IoSmmuPageOps &ops, UINT32 inputBits,
                                      UINT32 outputBits, UINT32 maxL2Slots, UINT32 maxL3Slots)
{
    if (root_.virt) return IoSmmuStatus::Argument;
    if (!ops.allocPage) return IoSmmuStatus::Argument;
    if ((ops.allocMeta != nullptr) != (ops.freeMeta != nullptr)) return IoSmmuStatus::Argument;
    if (!ValidInputBits(inputBits) || !ValidOutputBits(outputBits)) return IoSmmuStatus::Argument;
    if (maxL2Slots == 0u || maxL2Slots > kEntriesPerTable) return IoSmmuStatus::Argument;
    if (maxL3Slots == 0u || maxL3Slots >= (UINT32)kLutEmpty) return IoSmmuStatus::Argument;

    ops_ = ops;
    inputBits_ = inputBits;
    outputBits_ = outputBits;
    l2Max_ = maxL2Slots;
    l3Max_ = maxL3Slots;
    return IoSmmuStatus::Ok;
}

IoSmmuStatus IoSmmuPgtable::SetSlotStorage(IoSmmuSlot *l2Slots, UINT32 l2Cap,
                                           IoSmmuSlot *l3Slots, UINT32 l3Cap)
{
    if (root_.virt) return IoSmmuStatus::Argument;
    if (!l2Slots || l2Cap == 0u || !l3Slots || l3Cap == 0u) return IoSmmuStatus::Argument;
    extL2_ = l2Slots;
    extL2Cap_ = l2Cap;
    extL3_ = l3Slots;
    extL3Cap_ = l3Cap;
    return IoSmmuStatus::Ok;
}

IoSmmuStatus IoSmmuPgtable::SetPoolRange(UINT64 paBase, UINT64 bytes)
{
    if (bytes == 0ull || ((paBase | bytes) & kPageMask) != 0ull) return IoSmmuStatus::Argument;
    if (paBase + (bytes - 1ull) < paBase) return IoSmmuStatus::Argument;
    poolRanges_[0] = IoSmmuPhysRange{paBase, bytes};
    poolRangeCount_ = 1u;
    return IoSmmuStatus::Ok;
}

IoSmmuStatus IoSmmuPgtable::AddPoolRange(UINT64 paBase, UINT64 bytes)
{
    if (bytes == 0ull || ((paBase | bytes) & kPageMask) != 0ull) return IoSmmuStatus::Argument;
    if (paBase + (bytes - 1ull) < paBase) return IoSmmuStatus::Argument;
    if (poolRangeCount_ >= kMaxPoolRanges) return IoSmmuStatus::SlotFull;
    poolRanges_[poolRangeCount_++] = IoSmmuPhysRange{paBase, bytes};
    return IoSmmuStatus::Ok;
}

VOID IoSmmuPgtable::ClearPoolRanges()
{
    for (UINT32 i = 0; i < kMaxPoolRanges; ++i) poolRanges_[i] = IoSmmuPhysRange{};
    poolRangeCount_ = 0u;
}

VOID IoSmmuPgtable::CleanDcache(VOID *va, BYTES bytes) const
{
    if (ops_.cleanDcache && va && bytes > 0u) {
        ops_.cleanDcache(ops_.ctx, va, bytes);
    }
}

VOID IoSmmuPgtable::Barrier() const
{
    if (ops_.barrier) {
        ops_.barrier(ops_.ctx);
    } else {
        DefaultBarrier();
    }
}

IoSmmuStatus IoSmmuPgtable::AllocTablePage(IoSmmuTablePage *out)
{
    if (!out || !ops_.allocPage) return IoSmmuStatus::Argument;
    UINT64 pa = 0ull;
    UINT64 *va = ops_.allocPage(ops_.ctx, &pa);
    if (!va) return IoSmmuStatus::OutOfMemory;

    const UINT64 outputLimit = LimitForBits(outputBits_);
    if (pa == 0ull || (pa & kPageMask) != 0ull) {
        if (ops_.freePage) ops_.freePage(ops_.ctx, va, pa);
        return IoSmmuStatus::BadAlignment;
    }
    if (!RangeWithinLimit(pa, kPageBytes, outputLimit)) {
        if (ops_.freePage) ops_.freePage(ops_.ctx, va, pa);
        return IoSmmuStatus::OutputRange;
    }

    ZeroU64(va, kEntriesPerTable);
    CleanDcache(va, (BYTES)kPageBytes);
    out->virt = va;
    out->pa = pa;
    return IoSmmuStatus::Ok;
}

VOID IoSmmuPgtable::FreeTablePage(const IoSmmuTablePage &page)
{
    if (page.virt && ops_.freePage) {
        ops_.freePage(ops_.ctx, page.virt, page.pa);
    }
}

IoSmmuStatus IoSmmuPgtable::GrowSlots(IoSmmuSlot **slots, UINT32 *cap, UINT32 used, UINT32 limit,
                                      BOOL *ownsSlots, IoSmmuSlot *inlineBuf, UINT32 inlineCap)
{
    if (!slots || !cap || !ownsSlots) return IoSmmuStatus::Argument;

    if (*slots == nullptr) {
        if (ops_.allocMeta) {
            UINT32 ncap = kSlotStart;
            if (ncap > limit) ncap = limit;
            IoSmmuSlot *fresh =
                static_cast<IoSmmuSlot *>(ops_.allocMeta(ops_.ctx, (BYTES)(sizeof(IoSmmuSlot) * ncap)));
            if (!fresh) return IoSmmuStatus::OutOfMemory;
            ZeroSlots(fresh, ncap);
            *slots = fresh;
            *cap = ncap;
            *ownsSlots = TRUE;
            return IoSmmuStatus::Ok;
        }
        /* No heap metadata allocator: bind caller-provided external storage or inline fallback. */
        IoSmmuSlot *backing = inlineBuf;
        UINT32 backingCap = inlineCap;
        if (slots == &l2_ && extL2_ != nullptr) {
            backing = extL2_;
            backingCap = extL2Cap_;
        } else if (slots == &l3_ && extL3_ != nullptr) {
            backing = extL3_;
            backingCap = extL3Cap_;
        }
        if (backingCap > limit) backingCap = limit;
        if (backingCap == 0u) return IoSmmuStatus::SlotFull;
        ZeroSlots(backing, backingCap);
        *slots = backing;
        *cap = backingCap;
        *ownsSlots = FALSE;
        return IoSmmuStatus::Ok;
    }

    if (!*ownsSlots || !ops_.allocMeta) return IoSmmuStatus::SlotFull;

    UINT32 ncap = (*cap) * 2u;
    if (ncap < *cap || ncap > limit) ncap = limit;
    if (ncap <= *cap) return IoSmmuStatus::SlotFull;

    IoSmmuSlot *grown =
        static_cast<IoSmmuSlot *>(ops_.allocMeta(ops_.ctx, (BYTES)(sizeof(IoSmmuSlot) * ncap)));
    if (!grown) return IoSmmuStatus::OutOfMemory;

    CopySlots(grown, *slots, used);
    ZeroSlots(grown + used, ncap - used);
    ops_.freeMeta(ops_.ctx, *slots, (BYTES)(sizeof(IoSmmuSlot) * (*cap)));
    *slots = grown;
    *cap = ncap;
    return IoSmmuStatus::Ok;
}

IoSmmuStatus IoSmmuPgtable::Alloc()
{
    if (poisoned_) return IoSmmuStatus::Poisoned;
    if (root_.virt) return IoSmmuStatus::Ok;
    if (!ops_.allocPage) return IoSmmuStatus::Argument;
    return AllocTablePage(&root_);
}

IoSmmuSlot *IoSmmuPgtable::FindL2(UINT32 l1Index) const
{
    for (UINT32 i = 0; i < l2Count_; ++i) {
        if (l2_[i].key == l1Index) return &l2_[i];
    }
    return nullptr;
}

IoSmmuSlot *IoSmmuPgtable::GetL2(UINT32 l1Index, IoSmmuStatus *outErr)
{
    if (outErr) *outErr = IoSmmuStatus::Ok;
    if (HasSharedL1(l1Index)) {
        if (outErr) *outErr = IoSmmuStatus::SharedProtected;
        return nullptr;
    }
    if (IoSmmuSlot *existing = FindL2(l1Index)) return existing;
    if (l2Count_ >= l2Max_) {
        if (outErr) *outErr = IoSmmuStatus::SlotFull;
        return nullptr;
    }
    if (l2Count_ == l2Cap_) {
        const IoSmmuStatus gr =
            GrowSlots(&l2_, &l2Cap_, l2Count_, l2Max_, &ownsL2_, inlineL2_, kInlineL2Cap);
        if (gr != IoSmmuStatus::Ok) {
            if (outErr) *outErr = gr;
            return nullptr;
        }
    }
    IoSmmuSlot &slot = l2_[l2Count_];
    const IoSmmuStatus ar = AllocTablePage(&slot.page);
    if (ar != IoSmmuStatus::Ok) {
        if (outErr) *outErr = ar;
        return nullptr;
    }
    slot.key = l1Index;
    slot.validCount = 0u;
    Barrier();
    root_.virt[l1Index] = MakeTableDesc(slot.page.pa);
    CleanDcache(&root_.virt[l1Index], (BYTES)sizeof(UINT64));
    return &l2_[l2Count_++];
}

IoSmmuSlot *IoSmmuPgtable::FindL3(UINT32 key) const
{
    const UINT32 l1 = (key >> 9u) & kIndexMask;
    if (l1 < kFastL1Count) {
        const UINT16 *const lut = l3Lut_[l1];
        if (lut) {
            const UINT16 idx = lut[key & kIndexMask];
            if (idx == kLutEmpty) return nullptr;
            if ((UINT32)idx < l3Count_ && l3_[idx].key == key) return &l3_[idx];
        }
    }
    for (UINT32 i = 0; i < l3Count_; ++i) {
        if (l3_[i].key == key) return &l3_[i];
    }
    return nullptr;
}

VOID IoSmmuPgtable::RegisterL3(UINT32 key, UINT32 index)
{
    const UINT32 l1 = (key >> 9u) & kIndexMask;
    if (l1 >= kFastL1Count || index >= (UINT32)kLutEmpty || !ops_.allocMeta) return;
    UINT16 *lut = l3Lut_[l1];
    if (!lut) {
        lut = static_cast<UINT16 *>(
            ops_.allocMeta(ops_.ctx, (BYTES)(sizeof(UINT16) * kEntriesPerTable)));
        if (!lut) return; /* graceful fallback to linear L3 scan */
        for (UINT32 i = 0; i < kEntriesPerTable; ++i) lut[i] = kLutEmpty;
        l3Lut_[l1] = lut;
    }
    lut[key & kIndexMask] = (UINT16)index;
}

VOID IoSmmuPgtable::UnregisterL3(UINT32 key)
{
    const UINT32 l1 = (key >> 9u) & kIndexMask;
    if (l1 < kFastL1Count && l3Lut_[l1]) {
        l3Lut_[l1][key & kIndexMask] = kLutEmpty;
    }
}

IoSmmuSlot *IoSmmuPgtable::SplitBlock(UINT32 key, IoSmmuStatus *outErr)
{
    if (outErr) *outErr = IoSmmuStatus::Ok;
    IoSmmuSlot *const l2 = GetL2((key >> 9u) & kIndexMask, outErr);
    if (!l2) return nullptr;
    const UINT64 l2e = l2->page.virt[key & kIndexMask];
    if (!IsBlockDesc(l2e)) {
        if (outErr) *outErr = IoSmmuStatus::Argument;
        return nullptr;
    }
    if (l3Count_ >= l3Max_) {
        if (outErr) *outErr = IoSmmuStatus::SlotFull;
        return nullptr;
    }
    if (l3Count_ == l3Cap_) {
        const IoSmmuStatus gr =
            GrowSlots(&l3_, &l3Cap_, l3Count_, l3Max_, &ownsL3_, inlineL3_, kInlineL3Cap);
        if (gr != IoSmmuStatus::Ok) {
            if (outErr) *outErr = gr;
            return nullptr;
        }
    }
    IoSmmuSlot &slot = l3_[l3Count_];
    const IoSmmuStatus ar = AllocTablePage(&slot.page);
    if (ar != IoSmmuStatus::Ok) {
        if (outErr) *outErr = ar;
        return nullptr;
    }
    slot.key = key;
    slot.validCount = (UINT16)kEntriesPerTable;

    const UINT64 basePa = DescOutputPa(l2e);
    const UINT64 leafAttrs = BlockDescToPageAttrs(l2e);
    for (UINT32 i = 0; i < kEntriesPerTable; ++i) {
        slot.page.virt[i] = MakePageLeafDesc(basePa + ((UINT64)i << kPageShift), leafAttrs);
    }
    CleanDcache(slot.page.virt, (BYTES)kPageBytes);

    const UINT32 slotIndex = l3Count_++;
    RegisterL3(key, slotIndex);

    /* Barrier before publishing parent L2 table descriptor: walker sees either the intact
     * 2 MiB block or the fully populated 512-entry L3 table, never an empty L3. */
    Barrier();
    l2->page.virt[key & kIndexMask] = MakeTableDesc(slot.page.pa);
    CleanDcache(&l2->page.virt[key & kIndexMask], (BYTES)sizeof(UINT64));
    return &l3_[slotIndex];
}

IoSmmuSlot *IoSmmuPgtable::GetL3(UINT32 key, IoSmmuStatus *outErr)
{
    if (outErr) *outErr = IoSmmuStatus::Ok;
    if (IoSmmuSlot *existing = FindL3(key)) return existing;
    if (l3Count_ >= l3Max_) {
        if (outErr) *outErr = IoSmmuStatus::SlotFull;
        return nullptr;
    }
    IoSmmuSlot *const l2 = GetL2((key >> 9u) & kIndexMask, outErr);
    if (!l2) return nullptr;
    if (IsBlockDesc(l2->page.virt[key & kIndexMask])) {
        return SplitBlock(key, outErr);
    }
    if (l3Count_ == l3Cap_) {
        const IoSmmuStatus gr =
            GrowSlots(&l3_, &l3Cap_, l3Count_, l3Max_, &ownsL3_, inlineL3_, kInlineL3Cap);
        if (gr != IoSmmuStatus::Ok) {
            if (outErr) *outErr = gr;
            return nullptr;
        }
    }
    IoSmmuSlot &slot = l3_[l3Count_];
    const IoSmmuStatus ar = AllocTablePage(&slot.page);
    if (ar != IoSmmuStatus::Ok) {
        if (outErr) *outErr = ar;
        return nullptr;
    }
    slot.key = key;
    slot.validCount = 0u;
    Barrier();
    l2->page.virt[key & kIndexMask] = MakeTableDesc(slot.page.pa);
    CleanDcache(&l2->page.virt[key & kIndexMask], (BYTES)sizeof(UINT64));
    const UINT32 slotIndex = l3Count_++;
    RegisterL3(key, slotIndex);
    return &l3_[slotIndex];
}

BOOL IoSmmuPgtable::ReclaimL3(UINT32 key, IoSmmuSlot *slot)
{
    if (!slot || !reclaimL3_) return FALSE;
    if (retiredCount_ >= kRetiredMax) return FALSE;
    const UINT32 l1 = (key >> 9u) & kIndexMask;
    if (HasSharedL1(l1)) return FALSE;
    IoSmmuSlot *const l2 = FindL2(l1);
    if (!l2) return FALSE;
    if (!IsTableDesc(l2->page.virt[key & kIndexMask])) return FALSE;
    if (slot < l3_ || slot >= l3_ + l3Count_) return FALSE;

    /* 1. Unlink from parent L2 + PoC clean + barrier BEFORE caller's TLBI. */
    l2->page.virt[key & kIndexMask] = 0ull;
    CleanDcache(&l2->page.virt[key & kIndexMask], (BYTES)sizeof(UINT64));
    Barrier();

    /* 2. Remove from O(1) LUT. */
    UnregisterL3(key);

    /* 3. Swap-remove from l3_[] and update moved slot's LUT index. */
    const UINT32 index = (UINT32)(slot - l3_);
    const IoSmmuTablePage retired = slot->page;
    slot->page = IoSmmuTablePage{};
    slot->validCount = 0u;
    const UINT32 last = l3Count_ - 1u;
    if (index != last) {
        l3_[index] = l3_[last];
        const UINT32 movedL1 = (l3_[index].key >> 9u) & kIndexMask;
        if (movedL1 < kFastL1Count && l3Lut_[movedL1]) {
            l3Lut_[movedL1][l3_[index].key & kIndexMask] = (UINT16)index;
        }
    }
    l3_[last] = IoSmmuSlot{};
    l3Count_ = last;

    /* 4. Queue for deferred post-TLBI free (NEVER free here!). */
    retiredL3_[retiredCount_++] = retired;
    return TRUE;
}

UINT32 IoSmmuPgtable::DrainRetiredInternal()
{
    if (retiredCount_ == 0u) return 0u;
    UINT32 n = 0u;
    for (UINT32 i = 0; i < retiredCount_; ++i) {
        if (retiredL3_[i].virt) {
            FreeTablePage(retiredL3_[i]);
            ++n;
        }
        retiredL3_[i] = IoSmmuTablePage{};
    }
    retiredCount_ = 0u;
    return n;
}

UINT32 IoSmmuPgtable::DrainRetiredL3()
{
    const UINT32 n = DrainRetiredInternal();
    if (n > 0u) {
        __atomic_fetch_add(&l3Reclaimed_, (UINT64)n, __ATOMIC_RELAXED);
    }
    return n;
}

BOOL IoSmmuPgtable::OverlapsProtectedPool(UINT64 pa, UINT64 bytes) const
{
    for (UINT32 i = 0; i < poolRangeCount_; ++i) {
        if (RangesOverlap(pa, bytes, poolRanges_[i].base, poolRanges_[i].bytes)) return TRUE;
    }
    /* Always guard owned root L1 and L2 table pages against DMA self-mapping. */
    if (root_.pa != 0ull && RangesOverlap(pa, bytes, root_.pa, kPageBytes)) return TRUE;
    for (UINT32 i = 0; i < l2Count_; ++i) {
        if (l2_[i].page.pa != 0ull && RangesOverlap(pa, bytes, l2_[i].page.pa, kPageBytes)) {
            return TRUE;
        }
    }
    return FALSE;
}

BOOL IoSmmuPgtable::CheckSharedRange(UINT64 iova, UINT64 bytes) const
{
    const UINT32 firstL1 = L1Index(iova);
    const UINT32 lastL1 = L1Index(iova + (bytes - 1ull));
    for (UINT32 k = firstL1; k <= lastL1; ++k) {
        if (HasSharedL1(k)) return TRUE;
    }
    return FALSE;
}

BOOL IoSmmuPgtable::RollbackPass1(UINT32 savedL2Count, UINT32 savedL3Count)
{
    if (l3Count_ == savedL3Count && l2Count_ == savedL2Count) return TRUE;
    if (!ops_.freePage) {
        /* Cannot return newly allocated pages without freePage: caller must poison. */
        return FALSE;
    }

    /* Unlink and free any newly allocated EMPTY L3 tables (preserve split blocks with
     * validCount > 0 because they preserve existing translations equivalently). */
    for (UINT32 i = l3Count_; i > savedL3Count; --i) {
        const UINT32 idx = i - 1u;
        if (l3_[idx].validCount != 0u) continue;
        const UINT32 key = l3_[idx].key;
        const UINT32 l1 = (key >> 9u) & kIndexMask;
        if (IoSmmuSlot *l2 = FindL2(l1)) {
            l2->page.virt[key & kIndexMask] = 0ull;
            CleanDcache(&l2->page.virt[key & kIndexMask], (BYTES)sizeof(UINT64));
        }
        UnregisterL3(key);
        FreeTablePage(l3_[idx].page);
        const UINT32 last = l3Count_ - 1u;
        if (idx != last) {
            l3_[idx] = l3_[last];
            const UINT32 movedL1 = (l3_[idx].key >> 9u) & kIndexMask;
            if (movedL1 < kFastL1Count && l3Lut_[movedL1]) {
                l3Lut_[movedL1][l3_[idx].key & kIndexMask] = (UINT16)idx;
            }
        }
        l3_[last] = IoSmmuSlot{};
        l3Count_ = last;
    }

    /* Unlink and free any newly allocated EMPTY L2 tables. */
    for (UINT32 i = l2Count_; i > savedL2Count; --i) {
        const UINT32 idx = i - 1u;
        BOOL empty = TRUE;
        for (UINT32 e = 0; e < kEntriesPerTable; ++e) {
            if (l2_[idx].page.virt[e] != 0ull) {
                empty = FALSE;
                break;
            }
        }
        if (!empty) continue;
        const UINT32 l1 = l2_[idx].key;
        root_.virt[l1] = 0ull;
        CleanDcache(&root_.virt[l1], (BYTES)sizeof(UINT64));
        FreeTablePage(l2_[idx].page);
        const UINT32 last = l2Count_ - 1u;
        if (idx != last) {
            l2_[idx] = l2_[last];
        }
        l2_[last] = IoSmmuSlot{};
        l2Count_ = last;
    }

    Barrier();
    return TRUE;
}

IoSmmuStatus IoSmmuPgtable::Map(UINT64 iova, UINT64 pa, BYTES bytes, UINT64 leafBits,
                                BOOL *overwroteValid)
{
    if (overwroteValid) *overwroteValid = FALSE;
    if (poisoned_) return IoSmmuStatus::Poisoned;
    if (!root_.virt) return IoSmmuStatus::NotAllocated;
    if (bytes == 0u || (iova & kPageMask) != 0ull || (pa & kPageMask) != 0ull ||
        ((UINT64)bytes & kPageMask) != 0ull) {
        return IoSmmuStatus::Argument;
    }

    const UINT64 inputLimit = LimitForBits(inputBits_);
    const UINT64 outputLimit = LimitForBits(outputBits_);
    if (!RangeWithinLimit(iova, (UINT64)bytes, inputLimit) ||
        !RangeWithinLimit(pa, (UINT64)bytes, outputLimit)) {
        return IoSmmuStatus::AddressRange;
    }
    if (CheckSharedRange(iova, (UINT64)bytes)) return IoSmmuStatus::SharedProtected;
    if (OverlapsProtectedPool(pa, (UINT64)bytes)) return IoSmmuStatus::PoolOverlap;

    const auto blockEligible = [this](UINT64 va, UINT64 paddr, UINT64 span) -> BOOL {
        return (largePages_ && span == kBlockBytes && (va & kBlockMask) == 0ull &&
                (paddr & kBlockMask) == 0ull)
                   ? TRUE
                   : FALSE;
    };

    const UINT32 savedL2 = l2Count_;
    const UINT32 savedL3 = l3Count_;
    BOOL sawOverwrite = FALSE;

    /* Pass 1: allocate all L2/L3 tables before writing a single leaf. Clean OOM rolls back
     * newly allocated empty tables without poisoning the page table. */
    {
        UINT64 off = 0ull;
        while (off < (UINT64)bytes) {
            const UINT64 va = iova + off;
            const UINT32 key = L2Key(va);
            const UINT64 blockEnd = ((UINT64)key + 1ull) << kBlockShift;
            UINT64 span = blockEnd - va;
            if (span > (UINT64)bytes - off) span = (UINT64)bytes - off;

            BOOL useBlock = FALSE;
            IoSmmuStatus err = IoSmmuStatus::Ok;
            if (blockEligible(va, pa + off, span)) {
                IoSmmuSlot *const l2 = GetL2((key >> 9u) & kIndexMask, &err);
                if (!l2) {
                    if (!RollbackPass1(savedL2, savedL3)) poisoned_ = TRUE;
                    return err;
                }
                const UINT64 cur = l2->page.virt[key & kIndexMask];
                if (cur == 0ull) {
                    useBlock = TRUE;
                } else if (IsBlockDesc(cur)) {
                    useBlock = TRUE;
                    sawOverwrite = TRUE;
                }
            }
            if (!useBlock && !GetL3(key, &err)) {
                if (!RollbackPass1(savedL2, savedL3)) poisoned_ = TRUE;
                return err;
            }
            off += span;
        }
    }

    /* Pass 2: write descriptors (all required tables are already present). */
    BOOL modifiedAny = FALSE;
    UINT64 off = 0ull;
    while (off < (UINT64)bytes) {
        const UINT64 va = iova + off;
        const UINT32 key = L2Key(va);
        const UINT64 blockEnd = ((UINT64)key + 1ull) << kBlockShift;
        UINT64 span = blockEnd - va;
        if (span > (UINT64)bytes - off) span = (UINT64)bytes - off;
        const UINT64 paddr = pa + off;

        if (blockEligible(va, paddr, span)) {
            IoSmmuSlot *const l2 = FindL2((key >> 9u) & kIndexMask);
            if (l2 && !IsTableDesc(l2->page.virt[key & kIndexMask])) {
                l2->page.virt[key & kIndexMask] = MakeBlock2MDesc(paddr, leafBits);
                CleanDcache(&l2->page.virt[key & kIndexMask], (BYTES)sizeof(UINT64));
                __atomic_fetch_add(&largeMaps_, 1ull, __ATOMIC_RELAXED);
                modifiedAny = TRUE;
                off += span;
                continue;
            }
        }

        IoSmmuSlot *const l3 = FindL3(key);
        if (!l3) {
            if (modifiedAny) poisoned_ = TRUE;
            return poisoned_ ? IoSmmuStatus::Poisoned : IoSmmuStatus::OutOfMemory;
        }
        const UINT32 firstIdx = L3Index(va);
        const UINT32 pages = (UINT32)(span >> kPageShift);
        for (UINT32 n = 0; n < pages; ++n) {
            UINT64 &pte = l3->page.virt[firstIdx + n];
            if (IsValidDesc(pte)) {
                sawOverwrite = TRUE;
            } else if (l3->validCount < kEntriesPerTable) {
                ++l3->validCount;
            }
            pte = MakePageLeafDesc(paddr + ((UINT64)n << kPageShift), leafBits);
            modifiedAny = TRUE;
        }
        CleanDcache(&l3->page.virt[firstIdx], (BYTES)((UINT64)pages * sizeof(UINT64)));
        off += span;
    }

    Barrier();
    if (overwroteValid) *overwroteValid = sawOverwrite;
    return IoSmmuStatus::Ok;
}

IoSmmuStatus IoSmmuPgtable::MapScatter(UINT64 iova, const UINT64 *pagePas, UINT32 pageCount,
                                       UINT64 leafBits, BOOL *overwroteValid)
{
    if (overwroteValid) *overwroteValid = FALSE;
    if (poisoned_) return IoSmmuStatus::Poisoned;
    if (!root_.virt) return IoSmmuStatus::NotAllocated;
    if (!pagePas || pageCount == 0u || (iova & kPageMask) != 0ull) {
        return IoSmmuStatus::Argument;
    }

    const UINT64 totalBytes = (UINT64)pageCount << kPageShift;
    const UINT64 inputLimit = LimitForBits(inputBits_);
    const UINT64 outputLimit = LimitForBits(outputBits_);
    if (totalBytes == 0ull || !RangeWithinLimit(iova, totalBytes, inputLimit)) {
        return IoSmmuStatus::AddressRange;
    }
    if (CheckSharedRange(iova, totalBytes)) return IoSmmuStatus::SharedProtected;

    /* Pre-validate every physical page before touching any table. */
    for (UINT32 p = 0; p < pageCount; ++p) {
        const UINT64 pa = pagePas[p];
        if ((pa & kPageMask) != 0ull) return IoSmmuStatus::Argument;
        if (!RangeWithinLimit(pa, kPageBytes, outputLimit)) return IoSmmuStatus::AddressRange;
        if (OverlapsProtectedPool(pa, kPageBytes)) return IoSmmuStatus::PoolOverlap;
    }

    const UINT32 savedL2 = l2Count_;
    const UINT32 savedL3 = l3Count_;

    /* Pass 1: prepare every L3 across [iova, iova + totalBytes). */
    {
        UINT64 off = 0ull;
        while (off < totalBytes) {
            const UINT64 va = iova + off;
            const UINT32 key = L2Key(va);
            const UINT64 blockEnd = ((UINT64)key + 1ull) << kBlockShift;
            UINT64 span = blockEnd - va;
            if (span > totalBytes - off) span = totalBytes - off;

            IoSmmuStatus err = IoSmmuStatus::Ok;
            if (!GetL3(key, &err)) {
                if (!RollbackPass1(savedL2, savedL3)) poisoned_ = TRUE;
                return err;
            }
            off += span;
        }
    }

    /* Pass 2: populate L3 leaf descriptors. */
    BOOL sawOverwrite = FALSE;
    BOOL modifiedAny = FALSE;
    UINT32 pageCursor = 0u;
    UINT64 off = 0ull;
    while (off < totalBytes) {
        const UINT64 va = iova + off;
        const UINT32 key = L2Key(va);
        const UINT64 blockEnd = ((UINT64)key + 1ull) << kBlockShift;
        UINT64 span = blockEnd - va;
        if (span > totalBytes - off) span = totalBytes - off;

        IoSmmuSlot *const l3 = FindL3(key);
        if (!l3) {
            if (modifiedAny) poisoned_ = TRUE;
            return poisoned_ ? IoSmmuStatus::Poisoned : IoSmmuStatus::OutOfMemory;
        }
        const UINT32 firstIdx = L3Index(va);
        const UINT32 pages = (UINT32)(span >> kPageShift);
        for (UINT32 n = 0; n < pages; ++n) {
            UINT64 &pte = l3->page.virt[firstIdx + n];
            if (IsValidDesc(pte)) {
                sawOverwrite = TRUE;
            } else if (l3->validCount < kEntriesPerTable) {
                ++l3->validCount;
            }
            pte = MakePageLeafDesc(pagePas[pageCursor++], leafBits);
            modifiedAny = TRUE;
        }
        CleanDcache(&l3->page.virt[firstIdx], (BYTES)((UINT64)pages * sizeof(UINT64)));
        off += span;
    }

    Barrier();
    if (overwroteValid) *overwroteValid = sawOverwrite;
    return IoSmmuStatus::Ok;
}

IoSmmuStatus IoSmmuPgtable::Unmap(UINT64 iova, BYTES bytes)
{
    if (poisoned_) return IoSmmuStatus::Poisoned;
    if (!root_.virt) return IoSmmuStatus::NotAllocated;
    if (bytes == 0u || (iova & kPageMask) != 0ull || ((UINT64)bytes & kPageMask) != 0ull) {
        return IoSmmuStatus::Argument;
    }
    if (!RangeWithinLimit(iova, (UINT64)bytes, LimitForBits(inputBits_))) {
        return IoSmmuStatus::AddressRange;
    }
    if (CheckSharedRange(iova, (UINT64)bytes)) return IoSmmuStatus::SharedProtected;

    BOOL modifiedAny = FALSE;
    UINT64 off = 0ull;
    while (off < (UINT64)bytes) {
        const UINT64 va = iova + off;
        const UINT32 key = L2Key(va);
        const UINT64 blockEnd = ((UINT64)key + 1ull) << kBlockShift;
        UINT64 span = blockEnd - va;
        if (span > (UINT64)bytes - off) span = (UINT64)bytes - off;

        if (IoSmmuSlot *const l2 = FindL2((key >> 9u) & kIndexMask)) {
            const UINT64 l2e = l2->page.virt[key & kIndexMask];
            if (IsBlockDesc(l2e)) {
                (VOID)__atomic_exchange_n(&blockUnmapped_, TRUE, __ATOMIC_ACQ_REL);
                if (span == kBlockBytes && (va & kBlockMask) == 0ull) {
                    l2->page.virt[key & kIndexMask] = 0ull;
                    CleanDcache(&l2->page.virt[key & kIndexMask], (BYTES)sizeof(UINT64));
                    Barrier();
                    modifiedAny = TRUE;
                    off += span;
                    continue;
                }
                IoSmmuStatus splitErr = IoSmmuStatus::Ok;
                if (!SplitBlock(key, &splitErr)) {
                    /* If earlier segments were already unmapped, we cannot restore their old
                     * descriptors: poison the table so callers cannot proceed on half-unmapped
                     * state. If nothing was modified yet, leave the table unpoisoned. */
                    if (modifiedAny) poisoned_ = TRUE;
                    return splitErr != IoSmmuStatus::Ok ? splitErr : IoSmmuStatus::OutOfMemory;
                }
            }
        }

        IoSmmuSlot *const l3 = FindL3(key);
        if (l3) {
            const UINT32 firstIdx = L3Index(va);
            const UINT32 pages = (UINT32)(span >> kPageShift);
            BOOL clearedAny = FALSE;
            for (UINT32 n = 0; n < pages; ++n) {
                UINT64 &pte = l3->page.virt[firstIdx + n];
                if (!IsValidDesc(pte)) continue;
                pte = 0ull;
                clearedAny = TRUE;
                modifiedAny = TRUE;
                if (l3->validCount > 0u) --l3->validCount;
            }
            if (clearedAny) {
                CleanDcache(&l3->page.virt[firstIdx], (BYTES)((UINT64)pages * sizeof(UINT64)));
            }
            if (l3->validCount == 0u && reclaimL3_) {
                (VOID)ReclaimL3(key, l3);
            }
        }
        off += span;
    }

    if (modifiedAny) Barrier();
    return IoSmmuStatus::Ok;
}

IoSmmuStatus IoSmmuPgtable::EnsureL2(UINT32 l1Index, UINT64 *outL1Desc)
{
    if (poisoned_) return IoSmmuStatus::Poisoned;
    if (!root_.virt) return IoSmmuStatus::NotAllocated;
    if (l1Index >= L1EntriesForInputBits(inputBits_) || !outL1Desc) return IoSmmuStatus::Argument;
    IoSmmuStatus err = IoSmmuStatus::Ok;
    IoSmmuSlot *const l2 = GetL2(l1Index, &err);
    if (!l2) return err;
    *outL1Desc = MakeTableDesc(l2->page.pa);
    return IoSmmuStatus::Ok;
}

IoSmmuStatus IoSmmuPgtable::BindSharedL1(UINT32 l1Index, UINT64 l1Desc)
{
    if (poisoned_) return IoSmmuStatus::Poisoned;
    if (!root_.virt) return IoSmmuStatus::NotAllocated;
    if (l1Index >= L1EntriesForInputBits(inputBits_)) return IoSmmuStatus::Argument;
    if (!IsTableDesc(l1Desc) || (l1Desc & kLeafLowerAttrMask) != 0ull ||
        (l1Desc & kDescReservedHiMask) != 0ull) {
        return IoSmmuStatus::Argument;
    }
    const UINT64 childPa = l1Desc & kPaMask;
    if (childPa == 0ull || childPa == root_.pa ||
        !RangeWithinLimit(childPa, kPageBytes, LimitForBits(outputBits_))) {
        return IoSmmuStatus::Argument;
    }
    if (FindL2(l1Index) != nullptr) return IoSmmuStatus::Argument;

    root_.virt[l1Index] = l1Desc;
    CleanDcache(&root_.virt[l1Index], (BYTES)sizeof(UINT64));
    Barrier();
    sharedL1Bitmap_[l1Index >> 6u] |= (1ull << (l1Index & 63u));
    return IoSmmuStatus::Ok;
}

IoSmmuStatus IoSmmuPgtable::Describe(UINT64 iova, UINT64 *outL1, UINT64 *outL2,
                                     UINT64 *outL3) const
{
    if (!outL1 || !outL2 || !outL3) return IoSmmuStatus::Argument;
    *outL1 = *outL2 = *outL3 = 0ull;
    if (!root_.virt) return IoSmmuStatus::NotAllocated;
    if (iova >= LimitForBits(inputBits_)) return IoSmmuStatus::AddressRange;

    const UINT32 i1 = L1Index(iova);
    *outL1 = root_.virt[i1];
    if (!IsTableDesc(*outL1)) return IoSmmuStatus::Ok;
    const IoSmmuSlot *const l2 = FindL2(i1);
    if (!l2) return IoSmmuStatus::Ok;

    *outL2 = l2->page.virt[L2Index(iova)];
    if (IsBlockDesc(*outL2)) {
        *outL3 = *outL2;
        return IoSmmuStatus::Ok;
    }
    if (!IsTableDesc(*outL2)) return IoSmmuStatus::Ok;
    if (const IoSmmuSlot *const l3 = FindL3(L2Key(iova))) {
        *outL3 = l3->page.virt[L3Index(iova)];
    }
    return IoSmmuStatus::Ok;
}

IoSmmuStatus IoSmmuPgtable::DumpL3Range(UINT64 iova, UINT32 startIndex, UINT32 count,
                                        UINT64 *out) const
{
    if (!out || count == 0u) return IoSmmuStatus::Argument;
    ZeroU64(out, count);
    if (!root_.virt) return IoSmmuStatus::NotAllocated;
    if (iova >= LimitForBits(inputBits_)) return IoSmmuStatus::AddressRange;

    const UINT32 i1 = L1Index(iova);
    if (!IsTableDesc(root_.virt[i1])) return IoSmmuStatus::Ok;
    const IoSmmuSlot *const l2 = FindL2(i1);
    if (!l2) return IoSmmuStatus::Ok;

    const UINT64 l2e = l2->page.virt[L2Index(iova)];
    if (IsBlockDesc(l2e)) {
        const UINT64 basePa = DescOutputPa(l2e);
        const UINT64 attrs = BlockDescToPageAttrs(l2e);
        for (UINT32 j = 0; j < count && (startIndex + j) < kEntriesPerTable; ++j) {
            out[j] = MakePageLeafDesc(basePa + ((UINT64)(startIndex + j) << kPageShift), attrs);
        }
        return IoSmmuStatus::Ok;
    }
    if (!IsTableDesc(l2e)) return IoSmmuStatus::Ok;
    if (const IoSmmuSlot *const l3 = FindL3(L2Key(iova))) {
        for (UINT32 j = 0; j < count && (startIndex + j) < kEntriesPerTable; ++j) {
            out[j] = l3->page.virt[startIndex + j];
        }
    }
    return IoSmmuStatus::Ok;
}

UINT64 IoSmmuPgtable::ReadL2Entry(UINT64 iova) const
{
    if (!root_.virt || iova >= LimitForBits(inputBits_)) return 0ull;
    const UINT32 i1 = L1Index(iova);
    if (HasSharedL1(i1)) return 0ull;
    const IoSmmuSlot *const l2 = FindL2(i1);
    if (!l2 || !l2->page.virt) return 0ull;
    return l2->page.virt[L2Index(iova)];
}

BOOL IoSmmuPgtable::SelfReadPageThunk(VOID *ctx, UINT64 pa, UINT64 *outEntries512)
{
    const IoSmmuPgtable *const self = static_cast<const IoSmmuPgtable *>(ctx);
    if (!self || !outEntries512) return FALSE;
    if (self->root_.virt && self->root_.pa == pa) {
        CopyU64(outEntries512, self->root_.virt, kEntriesPerTable);
        return TRUE;
    }
    for (UINT32 i = 0; i < self->l2Count_; ++i) {
        if (self->l2_[i].page.virt && self->l2_[i].page.pa == pa) {
            CopyU64(outEntries512, self->l2_[i].page.virt, kEntriesPerTable);
            return TRUE;
        }
    }
    for (UINT32 i = 0; i < self->l3Count_; ++i) {
        if (self->l3_[i].page.virt && self->l3_[i].page.pa == pa) {
            CopyU64(outEntries512, self->l3_[i].page.virt, kEntriesPerTable);
            return TRUE;
        }
    }
    return FALSE;
}

IoSmmuStatus IoSmmuPgtable::Audit(IoSmmuAuditReport *outReport, UINT32 maxTableReads,
                                  IoSmmuAuditScratch *scratch) const
{
    if (!outReport) return IoSmmuStatus::Argument;
    *outReport = IoSmmuAuditReport{};
    if (!root_.virt) {
        outReport->status = IoSmmuStatus::NotAllocated;
        return IoSmmuStatus::NotAllocated;
    }

    IoSmmuAuditConfig cfg{};
    cfg.rootPa = root_.pa;
    cfg.inputBits = inputBits_;
    cfg.outputBits = outputBits_;
    cfg.poolRanges = poolRangeCount_ > 0u ? poolRanges_ : nullptr;
    cfg.poolRangeCount = poolRangeCount_;
    cfg.maxTableReads = maxTableReads;
    cfg.allowBlocks2M = TRUE;
    cfg.allowBlocks1G = FALSE;
    cfg.skipL1Mask = sharedL1Bitmap_[0];
    cfg.scratch = scratch;

    IoSmmuAuditScratch *ownedScratch = nullptr;
    if (!cfg.scratch && ops_.allocMeta && ops_.freeMeta) {
        ownedScratch = static_cast<IoSmmuAuditScratch *>(
            ops_.allocMeta(ops_.ctx, (BYTES)sizeof(IoSmmuAuditScratch)));
        if (ownedScratch) {
            ownedScratch->visitedPas = nullptr;
            ownedScratch->visitedCap = 0u;
            cfg.scratch = ownedScratch;
        }
    }

    const IoSmmuStatus status =
        IoSmmuAudit(cfg, &IoSmmuPgtable::SelfReadPageThunk,
                    const_cast<VOID *>(static_cast<const VOID *>(this)), outReport);

    if (ownedScratch) {
        ops_.freeMeta(ops_.ctx, ownedScratch, (BYTES)sizeof(IoSmmuAuditScratch));
    }
    return status;
}

VOID IoSmmuPgtable::Free()
{
    (VOID)DrainRetiredInternal();

    for (UINT32 i = 0; i < l3Count_; ++i) {
        FreeTablePage(l3_[i].page);
        l3_[i] = IoSmmuSlot{};
    }
    for (UINT32 i = 0; i < l2Count_; ++i) {
        FreeTablePage(l2_[i].page);
        l2_[i] = IoSmmuSlot{};
    }
    FreeTablePage(root_);
    root_ = IoSmmuTablePage{};

    if (ownsL3_ && l3_ && ops_.freeMeta) {
        ops_.freeMeta(ops_.ctx, l3_, (BYTES)(sizeof(IoSmmuSlot) * l3Cap_));
    }
    if (ownsL2_ && l2_ && ops_.freeMeta) {
        ops_.freeMeta(ops_.ctx, l2_, (BYTES)(sizeof(IoSmmuSlot) * l2Cap_));
    }
    l3_ = nullptr;
    l3Cap_ = 0u;
    l3Count_ = 0u;
    ownsL3_ = FALSE;
    l2_ = nullptr;
    l2Cap_ = 0u;
    l2Count_ = 0u;
    ownsL2_ = FALSE;

    for (UINT32 i = 0; i < kFastL1Count; ++i) {
        if (!l3Lut_[i]) continue;
        if (ops_.freeMeta) {
            ops_.freeMeta(ops_.ctx, l3Lut_[i], (BYTES)(sizeof(UINT16) * kEntriesPerTable));
        }
        l3Lut_[i] = nullptr;
    }

    for (UINT32 i = 0; i < kEntriesPerTable / 64u; ++i) {
        sharedL1Bitmap_[i] = 0ull;
    }

    poisoned_ = FALSE;
    blockUnmapped_ = FALSE;
}

} /* namespace dagu_qcom */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Implementation of the single-authority SM8250 Apps SMMU (0x15000000) controller.
 *
 * Freestanding C++: zero IOKit headers, zero DebugUtil, zero STL, zero libc headers,
 * zero static constructors (all file-scope state is zero-initialized .bss POD).
 */
#include "QcomAppsSmmu.h"

namespace dagu_qcom {

namespace {

/* ============================================================================================
 * File-Scope State (100% Zero-Initialized .bss POD — Zero Static Constructors)
 * ============================================================================================ */

struct SmrShadow {
    UINT32 smr;
    UINT32 s2cr;
    UINT16 sid;
    UINT16 mask;
    UINT16 attachCount;
    UINT8 cb;
    UINT8 valid;
    UINT8 owner;     /* QcomSmmuOwner */
    UINT8 immutable; /* R2: bootloader active translation */
};

struct CbShadow {
    UINT64 ttbr0;
    UINT32 cbar;
    UINT32 cba2r;
    UINT32 sctlr;
    UINT16 refCount;
    UINT8 owner;          /* QcomSmmuOwner */
    UINT8 immutable;      /* R2: active bootloader translation */
    UINT8 s2crReferenced; /* referenced by an invalid-SMR non-zero TRANSLATE S2CR */
};

struct AppsSmmuState {
    UINT8 adopted;
    UINT32 scr0;
    UINT32 acr;
    UINT32 idr0;
    UINT32 idr1;
    UINT32 idr2;
    UINT32 numSmr;
    UINT32 numCb;
    UINT32 pages;
    UINT32 cbBaseOff;
    UINT32 bypassBank;
    UINT32 bypassRefCount;
    UINT32 iasBits;
    UINT32 oasBits;
    UINT32 ubsBits;
    SmrShadow smr[kAppsSmmuMaxSmr];
    CbShadow cb[kAppsSmmuMaxCb];
};

DaguMmioWindow gMmioWin;
DaguMmioLock gLock = DAGU_MMIO_LOCK_INIT;
AppsSmmuState gState;

#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
struct HostIoSlots {
    VOID *ctx;
    UINT32 (*rd32)(VOID *ctx, UINT32 offset);
    VOID (*wr32)(VOID *ctx, UINT32 offset, UINT32 value);
    UINT64 (*rd64)(VOID *ctx, UINT32 offset);
    VOID (*wr64)(VOID *ctx, UINT32 offset, UINT64 value);
};

HostIoSlots gHostIo;
volatile UINT8 gHostIoBound;
#endif

/* Stack-only RAII guard for gLock (trivial inline ctor/dtor, zero static constructors). */
struct LockGuard {
    DaguMmioLock *lock;
    explicit LockGuard(DaguMmioLock *l) : lock(l) { daguMmioLockAcquire(lock); }
    ~LockGuard() { daguMmioLockRelease(lock); }
    LockGuard(const LockGuard &) = delete;
    LockGuard &operator=(const LockGuard &) = delete;
};

VOID ZeroBytes(VOID *dst, BYTES bytes)
{
    UINT8 *p = static_cast<UINT8 *>(dst);
    for (BYTES i = 0; i < bytes; ++i) p[i] = 0u;
}

inline VOID SmmuBarrierFull()
{
    daguMmioBarrierFull();
}

inline VOID SmmuBarrierSync()
{
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ __volatile__("dsb sy; isb" ::: "memory");
#else
    daguMmioBarrierFull();
#endif
}

/* ============================================================================================
 * Backend Dispatch (Must EnsureIoReady() Outside gLock Before Acquiring gLock)
 * ============================================================================================ */

BOOL EnsureIoReady()
{
#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
    if (__atomic_load_n(&gHostIoBound, __ATOMIC_ACQUIRE) != 0u) return TRUE;
#endif
    if (daguMmioIsReady(&gMmioWin) != FALSE) return TRUE;
    return daguMmioMapOnce(&gMmioWin, kAppsSmmuBase, kAppsSmmuSize, DAGU_MMIO_CACHE_INHIBIT);
}

BOOL IoReadyLocked()
{
#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
    if (__atomic_load_n(&gHostIoBound, __ATOMIC_ACQUIRE) != 0u) {
        return (gHostIo.rd32 != nullptr && gHostIo.wr32 != nullptr) ? TRUE : FALSE;
    }
#endif
    return daguMmioIsReady(&gMmioWin);
}

UINT32 IoRead32Locked(UINT32 off)
{
#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
    if (__atomic_load_n(&gHostIoBound, __ATOMIC_ACQUIRE) != 0u) {
        return gHostIo.rd32(gHostIo.ctx, off);
    }
#endif
    return daguMmioRd32(&gMmioWin, off);
}

VOID IoWrite32Locked(UINT32 off, UINT32 val)
{
#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
    if (__atomic_load_n(&gHostIoBound, __ATOMIC_ACQUIRE) != 0u) {
        gHostIo.wr32(gHostIo.ctx, off, val);
        return;
    }
#endif
    daguMmioWr32(&gMmioWin, off, val);
}

UINT64 IoRead64Locked(UINT32 off)
{
#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
    if (__atomic_load_n(&gHostIoBound, __ATOMIC_ACQUIRE) != 0u) {
        if (gHostIo.rd64 != nullptr) return gHostIo.rd64(gHostIo.ctx, off);
        const UINT64 hi = (UINT64)gHostIo.rd32(gHostIo.ctx, off + 4u);
        const UINT64 lo = (UINT64)gHostIo.rd32(gHostIo.ctx, off);
        return (hi << 32u) | lo;
    }
#endif
    /* SM8250 apps_smmu does not guarantee single 64-bit device accesses; split into two 32-bit
     * accesses (matching arm-smmu and Iris2Smmu). */
    const UINT64 hi = (UINT64)daguMmioRd32(&gMmioWin, off + 4u);
    const UINT64 lo = (UINT64)daguMmioRd32(&gMmioWin, off);
    return (hi << 32u) | lo;
}

VOID IoWrite64Locked(UINT32 off, UINT64 val)
{
#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
    if (__atomic_load_n(&gHostIoBound, __ATOMIC_ACQUIRE) != 0u) {
        if (gHostIo.wr64 != nullptr) {
            gHostIo.wr64(gHostIo.ctx, off, val);
            return;
        }
        /* Hi32 written before Lo32 so 64-bit CB registers (TTBR0/1, TLBIVA/TLBIVAL) latch the
         * upper ASID/PA bits before the low-word commit/trigger. */
        gHostIo.wr32(gHostIo.ctx, off + 4u, (UINT32)(val >> 32u));
        SmmuBarrierFull();
        gHostIo.wr32(gHostIo.ctx, off, (UINT32)(val & 0xFFFFFFFFu));
        return;
    }
#endif
    daguMmioWr32(&gMmioWin, off + 4u, (UINT32)(val >> 32u));
    daguMmioWr32(&gMmioWin, off, (UINT32)(val & 0xFFFFFFFFu));
}

/* ============================================================================================
 * Register Field & Ownership Predicates
 * ============================================================================================ */

inline UINT32 S2crTypeOf(UINT32 s2cr)
{
    return (s2cr >> kSmmuS2crTypeShift) & kSmmuS2crTypeMask;
}

inline UINT32 CbarTypeOf(UINT32 cbar)
{
    return (cbar >> kSmmuCbarTypeShift) & kSmmuCbarTypeMask;
}

inline BOOL IsCleanBypassBankState(UINT32 sctlr, UINT32 cbar, UINT32 cba2r)
{
    return (sctlr == 0u && cbar == IoSmmuCbFormat::kCbarBypass &&
            cba2r == IoSmmuCbFormat::kCba2rVa64)
               ? TRUE
               : FALSE;
}

/* Returns TRUE iff a firmware context bank is already non-translating Stage-1 with Stage-2
 * bypass (SCTLR.M == 0, CBAR.TYPE == S1_TRANS_S2_BYPASS, CBAR.VMID == 0), e.g. SM8250 UEFI
 * USB0 cb5 (SCTLR=0x000000e0, CBAR=0x0001f000, CBA2R=0x00000001). */
inline BOOL IsFirmwareBypassBankState(UINT32 sctlr, UINT32 cbar)
{
    return ((sctlr & IoSmmuCbFormat::kSctlrM) == 0u &&
            CbarTypeOf(cbar) == kSmmuCbarTypeS1TransS2Bypass &&
            (cbar & kSmmuCbarVmidMask) == 0u)
               ? TRUE
               : FALSE;
}

inline BOOL BankHardwareBusy(UINT32 cbar, UINT32 sctlr, UINT64 ttbr0)
{
    if ((sctlr & IoSmmuCbFormat::kSctlrM) != 0u) return TRUE;
    if ((ttbr0 & kPaMask) != 0ull) return TRUE;
    if ((cbar & kSmmuCbarVmidMask) != 0u) return TRUE;
    const UINT32 type = CbarTypeOf(cbar);
    if (type == kSmmuCbarTypeS1TransS2Fault || type == kSmmuCbarTypeS1TransS2Trans) return TRUE;
    return FALSE;
}

inline BOOL ValidDriverOwner(QcomSmmuOwner owner)
{
    return (owner != QcomSmmuOwner::Free && owner != QcomSmmuOwner::Bootloader &&
            owner != QcomSmmuOwner::SharedBypass)
               ? TRUE
               : FALSE;
}

/* ============================================================================================
 * Local Per-Bank TLBI & Fault Clearing (NEVER Touches GR0_TLBIALLNSNH)
 * ============================================================================================ */

QcomSmmuStatus PollCbTlbSyncLocked(UINT32 cbOff, UINT32 pollTries)
{
    const UINT32 tries = (pollTries != 0u) ? pollTries : kAppsSmmuDefaultTlbPollTries;
    IoWrite32Locked(cbOff + kSmmuCbTlbSync, 0u);
    SmmuBarrierFull();
    for (UINT32 i = 0u; i < tries; ++i) {
        if ((IoRead32Locked(cbOff + kSmmuCbTlbStatus) & kSmmuCbTlbStatusActive) == 0u) {
            return QcomSmmuStatus::Ok;
        }
        daguMmioSpinHint();
    }
    return QcomSmmuStatus::TlbSyncTimeout;
}

QcomSmmuStatus LocalTlbFlushLocked(UINT32 cbOff, UINT16 asid, UINT32 pollTries)
{
    /* Strictly per-bank localized invalidation (fixes D1-3): CB_S1_TLBIASID + CB_S1_TLBIALL
     * followed by CB_TLBSYNC + CB_TLBSTATUS poll. Global GR0_TLBIALLNSNH (0x68) is never touched. */
    IoWrite32Locked(cbOff + kSmmuCbS1TlbiAsid, (UINT32)asid);
    IoWrite32Locked(cbOff + kSmmuCbS1TlbiAll, 0u);
    return PollCbTlbSyncLocked(cbOff, pollTries);
}

UINT32 ClearCbFaultLocked(UINT32 cbOff)
{
    const UINT32 fsr = IoRead32Locked(cbOff + kSmmuCbFsr);
    if ((fsr & kSmmuCbFsrSs) != 0u) {
        IoWrite32Locked(cbOff + kSmmuCbResume, kSmmuCbResumeTerminate);
    }
    const UINT32 faults = fsr & kSmmuCbFsrFaultMask;
    if (faults != 0u) {
        IoWrite32Locked(cbOff + kSmmuCbFsr, faults);
    }
    return fsr;
}

QcomSmmuStatus ClearCacheLockIfNeededLocked(BOOL clearIfSet)
{
    if (!clearIfSet) return QcomSmmuStatus::Ok;
    const UINT32 acr = IoRead32Locked(kSmmuRegAcr);
    gState.acr = acr;
    if ((acr & kSmmuAcrCacheLock) == 0u) return QcomSmmuStatus::Ok;
    IoWrite32Locked(kSmmuRegAcr, acr & ~kSmmuAcrCacheLock);
    const UINT32 after = IoRead32Locked(kSmmuRegAcr);
    gState.acr = after;
    return ((after & kSmmuAcrCacheLock) == 0u) ? QcomSmmuStatus::Ok : QcomSmmuStatus::CacheLock;
}

/* ============================================================================================
 * AdoptLocked(): Idempotent Read-Only Discovery & Shadow State Initialization (R2)
 * ============================================================================================ */

BOOL CandidateBypassBankOkLocked(UINT32 bank)
{
    if (bank >= gState.numCb) return FALSE;
    const CbShadow &cb = gState.cb[bank];
    if (cb.immutable != 0u) return FALSE;
    if (BankHardwareBusy(cb.cbar, cb.sctlr, cb.ttbr0)) return FALSE;
    /* A bank already referenced by a live SMR or orphan S2CR is only usable as the shared bypass
     * bank if it is ALREADY in clean bypass state (SCTLR=0, CBAR=0x10000, CBA2R=1). */
    if (cb.refCount != 0u || cb.s2crReferenced != 0u) {
        return IsCleanBypassBankState(cb.sctlr, cb.cbar, cb.cba2r);
    }
    return (cb.owner == (UINT8)QcomSmmuOwner::Free ||
            cb.owner == (UINT8)QcomSmmuOwner::SharedBypass)
               ? TRUE
               : FALSE;
}

QcomSmmuStatus AdoptLocked()
{
    if (!IoReadyLocked()) return QcomSmmuStatus::NoWindow;
    if (gState.adopted != 0u) return QcomSmmuStatus::Ok;

    const UINT32 scr0 = IoRead32Locked(kSmmuRegScr0);
    const UINT32 acr = IoRead32Locked(kSmmuRegAcr);
    const UINT32 idr0 = IoRead32Locked(kSmmuRegIdr0);
    const UINT32 idr1 = IoRead32Locked(kSmmuRegIdr1);
    const UINT32 idr2 = IoRead32Locked(kSmmuRegIdr2);

    if ((idr0 & kSmmuIdr0S1Ts) == 0u || (idr2 & kSmmuIdr2Ptfs4K) == 0u) {
        return QcomSmmuStatus::UnsupportedGeom;
    }
    if ((idr1 & kSmmuIdr1PageSize64k) != 0u) {
        return QcomSmmuStatus::UnsupportedGeom;
    }

    const UINT32 numSmr = idr0 & kSmmuIdr0NumSmrMask;
    const UINT32 numCb = idr1 & kSmmuIdr1NumCbMask;
    const UINT32 pages = 1u << (((idr1 >> kSmmuIdr1NumPageNdxbShift) & kSmmuIdr1NumPageNdxbMask) + 1u);

    if (numSmr < 1u || numSmr > kAppsSmmuMaxSmr || numCb < 2u || numCb > kAppsSmmuMaxCb ||
        pages > 128u || (pages + numCb) * kAppsSmmuPageBytes > kAppsSmmuSize) {
        return QcomSmmuStatus::UnsupportedGeom;
    }
    if ((scr0 & kSmmuScr0ClientPd) != 0u) {
        return QcomSmmuStatus::ClientPd;
    }

    ZeroBytes(&gState, sizeof(gState));
    gState.scr0 = scr0;
    gState.acr = acr;
    gState.idr0 = idr0;
    gState.idr1 = idr1;
    gState.idr2 = idr2;
    gState.numSmr = numSmr;
    gState.numCb = numCb;
    gState.pages = pages;
    gState.cbBaseOff = pages * kAppsSmmuPageBytes;
    gState.bypassBank = kSmmuInvalidBank;
    gState.iasBits = QcomSmmuAddressBits((idr2 >> kSmmuIdr2IasShift) & kSmmuIdr2AddrMask);
    gState.oasBits = QcomSmmuAddressBits((idr2 >> kSmmuIdr2OasShift) & kSmmuIdr2AddrMask);
    gState.ubsBits = QcomSmmuAddressBits((idr2 >> kSmmuIdr2UbsShift) & kSmmuIdr2AddrMask);

    /* 1. Snapshot every context bank first so SMR scanning immediately knows each bank's state. */
    for (UINT32 b = 0u; b < numCb; ++b) {
        const UINT32 cbOff = SmmuCbPageOff(pages, b);
        CbShadow &cb = gState.cb[b];
        cb.cbar = IoRead32Locked(SmmuCbarOff(b));
        cb.cba2r = IoRead32Locked(SmmuCba2rOff(b));
        cb.sctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
        cb.ttbr0 = IoRead64Locked(cbOff + kSmmuCbTtbr0);
        cb.refCount = 0u;
        cb.s2crReferenced = 0u;
        cb.owner = (UINT8)QcomSmmuOwner::Free;
        cb.immutable = 0u;

        if ((cb.sctlr & IoSmmuCbFormat::kSctlrM) != 0u) {
            /* Actively translating at handoff -> owned by Bootloader & IMMUTABLE (R2). */
            cb.owner = (UINT8)QcomSmmuOwner::Bootloader;
            cb.immutable = 1u;
        } else if (BankHardwareBusy(cb.cbar, cb.sctlr, cb.ttbr0)) {
            /* Installed page table (TTBR0 != 0), stage-2 VMID, or stage-2 CBAR type -> occupied. */
            cb.owner = (UINT8)QcomSmmuOwner::Bootloader;
        }
    }

    /* 2. Snapshot every SMR/S2CR slot and freeze active bootloader translations (R2). */
    for (UINT32 i = 0u; i < numSmr; ++i) {
        const UINT32 smr = IoRead32Locked(SmmuSmrOff(i));
        const UINT32 s2cr = IoRead32Locked(SmmuS2crOff(i));
        const UINT32 s2crType = S2crTypeOf(s2cr);
        const UINT32 bank = s2cr & kSmmuS2crCbndxMask;

        SmrShadow &slot = gState.smr[i];
        slot.smr = smr;
        slot.s2cr = s2cr;
        slot.sid = (UINT16)(smr & kSmmuSmrSidMask);
        slot.mask = (UINT16)((smr >> kSmmuSmrMaskShift) & kSmmuSmrSidMask);
        slot.cb = (UINT8)bank;
        slot.valid = ((smr & kSmmuSmrValid) != 0u) ? 1u : 0u;
        slot.owner = (UINT8)QcomSmmuOwner::Free;
        slot.immutable = 0u;
        slot.attachCount = 0u;

        if (slot.valid != 0u) {
            slot.owner = (UINT8)QcomSmmuOwner::Bootloader;
            slot.attachCount = 1u;
            if (s2crType == kSmmuS2crTypeTranslate && bank < numCb) {
                CbShadow &cb = gState.cb[bank];
                cb.refCount++;
                if ((cb.sctlr & IoSmmuCbFormat::kSctlrM) != 0u) {
                    /* R2 red line: both the SMR and its translating CB are IMMUTABLE. */
                    slot.immutable = 1u;
                    cb.immutable = 1u;
                    cb.owner = (UINT8)QcomSmmuOwner::Bootloader;
                } else if (cb.owner == (UINT8)QcomSmmuOwner::Free) {
                    cb.owner = (UINT8)QcomSmmuOwner::Bootloader;
                }
            }
        } else {
            /* Half-installed or leftover S2CR (TYPE=TRANSLATE with non-zero fields) claims bank. */
            const UINT32 nonTypeBits = s2cr & ~(kSmmuS2crTypeMask << kSmmuS2crTypeShift);
            if (s2crType == kSmmuS2crTypeTranslate && nonTypeBits != 0u && bank < numCb) {
                gState.cb[bank].s2crReferenced = 1u;
                if (gState.cb[bank].owner == (UINT8)QcomSmmuOwner::Free) {
                    gState.cb[bank].owner = (UINT8)QcomSmmuOwner::Bootloader;
                }
            }
        }
    }

    /* 3. Select shared bypass bank: default numCb-1, scanning downward if translating/busy (D1-2). */
    for (UINT32 n = numCb; n > 0u; --n) {
        const UINT32 candidate = n - 1u;
        if (CandidateBypassBankOkLocked(candidate)) {
            gState.bypassBank = candidate;
            gState.bypassRefCount = gState.cb[candidate].refCount;
            gState.cb[candidate].owner = (UINT8)QcomSmmuOwner::SharedBypass;
            break;
        }
    }

    gState.adopted = 1u;
    return QcomSmmuStatus::Ok;
}

/* ============================================================================================
 * Slot & Bank Allocators (Locked)
 * ============================================================================================ */

UINT32 AllocFreeSmrLocked(BOOL preferHigh)
{
    if (preferHigh) {
        for (UINT32 n = gState.numSmr; n > 0u; --n) {
            const UINT32 i = n - 1u;
            if (gState.smr[i].valid == 0u && gState.smr[i].owner == (UINT8)QcomSmmuOwner::Free) {
                return i;
            }
        }
        return kSmmuInvalidSlot;
    }
    for (UINT32 i = 0u; i < gState.numSmr; ++i) {
        if (gState.smr[i].valid == 0u && gState.smr[i].owner == (UINT8)QcomSmmuOwner::Free) {
            return i;
        }
    }
    return kSmmuInvalidSlot;
}

BOOL CbAllocatableLocked(UINT32 bank)
{
    if (bank >= gState.numCb) return FALSE;
    if (bank == gState.bypassBank) return FALSE;
    const CbShadow &cb = gState.cb[bank];
    if (cb.immutable != 0u || cb.refCount != 0u || cb.s2crReferenced != 0u) return FALSE;
    if (cb.owner != (UINT8)QcomSmmuOwner::Free) return FALSE;

    /* Live hardware second opinion: never touch a bank that became busy externally. */
    const UINT32 cbOff = SmmuCbPageOff(gState.pages, bank);
    const UINT32 cbar = IoRead32Locked(SmmuCbarOff(bank));
    const UINT32 sctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
    const UINT64 ttbr0 = IoRead64Locked(cbOff + kSmmuCbTtbr0);
    return BankHardwareBusy(cbar, sctlr, ttbr0) ? FALSE : TRUE;
}

UINT32 AllocFreeCbLocked(BOOL preferHigh)
{
    if (preferHigh) {
        for (UINT32 n = gState.numCb; n > 0u; --n) {
            const UINT32 bank = n - 1u;
            if (CbAllocatableLocked(bank)) return bank;
        }
        return kSmmuInvalidBank;
    }
    for (UINT32 bank = 0u; bank < gState.numCb; ++bank) {
        if (CbAllocatableLocked(bank)) return bank;
    }
    return kSmmuInvalidBank;
}

/* ============================================================================================
 * Context-Bank Field Verification (MMU-500 Tolerances: int-008 TBI0/1, int-009 ASIDPNE)
 * ============================================================================================ */

struct CbVerifySpec {
    UINT32 cba2r;
    UINT32 cbar;
    UINT32 cbarMask;
    UINT32 ttbcr2;
    UINT32 ttbcr;
    UINT32 ttbcrMask;
    UINT64 ttbr0;
    UINT64 ttbr0Mask;
    UINT32 mair0;
    UINT32 sctlr;
    UINT32 sctlrMask;
    BOOL checkSctlr;
    BOOL requireM;
};

BOOL VerifyCbImageLocked(UINT32 cbOff, UINT32 bank, const CbVerifySpec &want,
                         QcomSmmuCbReg *outFailReg, UINT32 *outWrote, UINT32 *outRead,
                         UINT32 *outTolerated)
{
    if (outFailReg != nullptr) *outFailReg = QcomSmmuCbReg::None;
    if (outWrote != nullptr) *outWrote = 0u;
    if (outRead != nullptr) *outRead = 0u;
    if (outTolerated != nullptr) *outTolerated = 0u;

    /* 1. CBA2R.VA64 [0]. */
    const UINT32 gotCba2r = IoRead32Locked(SmmuCba2rOff(bank));
    if ((gotCba2r & IoSmmuCbFormat::kCba2rVa64) != (want.cba2r & IoSmmuCbFormat::kCba2rVa64)) {
        if (outFailReg != nullptr) *outFailReg = QcomSmmuCbReg::Cba2r;
        if (outWrote != nullptr) *outWrote = want.cba2r;
        if (outRead != nullptr) *outRead = gotCba2r;
        return FALSE;
    }

    /* 2. CBAR (default mask = TYPE [17:16]). */
    const UINT32 gotCbar = IoRead32Locked(SmmuCbarOff(bank));
    if ((gotCbar & want.cbarMask) != (want.cbar & want.cbarMask)) {
        if (outFailReg != nullptr) *outFailReg = QcomSmmuCbReg::Cbar;
        if (outWrote != nullptr) *outWrote = want.cbar;
        if (outRead != nullptr) *outRead = gotCbar;
        return FALSE;
    }

    /* 3. TTBCR2: all bits outside TBI0|TBI1 exact; TBI0|TBI1 (0x60) may read 1 when written 0
     *    (SM8250 MMU-500 int-008) but must not drop from 1 to 0. */
    const UINT32 gotTtbcr2 = IoRead32Locked(cbOff + kSmmuCbTtbcr2);
    const UINT32 tbiMask = IoSmmuCbFormat::kTtbcr2TbiMask;
    const UINT32 ttbcr2Diff = (want.ttbcr2 ^ gotTtbcr2) & ~tbiMask;
    const UINT32 ttbcr2BadDrop = want.ttbcr2 & ~gotTtbcr2 & tbiMask;
    if (outTolerated != nullptr) {
        *outTolerated |= (gotTtbcr2 & ~want.ttbcr2 & tbiMask);
    }
    if (ttbcr2Diff != 0u || ttbcr2BadDrop != 0u) {
        if (outFailReg != nullptr) *outFailReg = QcomSmmuCbReg::Ttbcr2;
        if (outWrote != nullptr) *outWrote = want.ttbcr2;
        if (outRead != nullptr) *outRead = gotTtbcr2;
        return FALSE;
    }

    /* 4. TTBCR (default mask = T0SZ [5:0]). */
    const UINT32 gotTtbcr = IoRead32Locked(cbOff + kSmmuCbTtbcr);
    if ((gotTtbcr & want.ttbcrMask) != (want.ttbcr & want.ttbcrMask)) {
        if (outFailReg != nullptr) *outFailReg = QcomSmmuCbReg::Ttbcr;
        if (outWrote != nullptr) *outWrote = want.ttbcr;
        if (outRead != nullptr) *outRead = gotTtbcr;
        return FALSE;
    }

    /* 5. TTBR0 (ASID + root PA). Report the mismatching 32-bit half for diagnostics. */
    const UINT64 gotTtbr0 = IoRead64Locked(cbOff + kSmmuCbTtbr0);
    const UINT64 ttbr0Diff = (want.ttbr0 ^ gotTtbr0) & want.ttbr0Mask;
    if (ttbr0Diff != 0ull) {
        const BOOL hiDiff = ((UINT32)(ttbr0Diff >> 32u) != 0u) ? TRUE : FALSE;
        if (outFailReg != nullptr) *outFailReg = QcomSmmuCbReg::Ttbr0;
        if (outWrote != nullptr) {
            *outWrote = hiDiff ? (UINT32)(want.ttbr0 >> 32u) : (UINT32)want.ttbr0;
        }
        if (outRead != nullptr) {
            *outRead = hiDiff ? (UINT32)(gotTtbr0 >> 32u) : (UINT32)gotTtbr0;
        }
        return FALSE;
    }

    /* 6. MAIR0 (exact 32-bit match). */
    const UINT32 gotMair0 = IoRead32Locked(cbOff + kSmmuCbMair0);
    if (gotMair0 != want.mair0) {
        if (outFailReg != nullptr) *outFailReg = QcomSmmuCbReg::Mair0;
        if (outWrote != nullptr) *outWrote = want.mair0;
        if (outRead != nullptr) *outRead = gotMair0;
        return FALSE;
    }

    /* 7. SCTLR (post-enable only): check required fields; tolerate ASIDPNE (bit 12) dropping
     *    1 -> 0 (SM8250 MMU-500 int-009) but never setting 0 -> 1. */
    if (want.checkSctlr) {
        const UINT32 gotSctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
        const UINT32 asidPne = IoSmmuCbFormat::kSctlrAsidPne;
        const UINT32 sctlrDiff = (want.sctlr ^ gotSctlr) & want.sctlrMask;
        const UINT32 badAsidSet =
            ((want.sctlrMask & asidPne) == 0u) ? (gotSctlr & ~want.sctlr & asidPne) : 0u;
        if (outTolerated != nullptr) {
            *outTolerated |= (want.sctlr & ~gotSctlr & asidPne);
        }
        const BOOL mMissing =
            (want.requireM && ((gotSctlr & IoSmmuCbFormat::kSctlrM) == 0u)) ? TRUE : FALSE;
        if (sctlrDiff != 0u || badAsidSet != 0u || mMissing) {
            if (outFailReg != nullptr) *outFailReg = QcomSmmuCbReg::Sctlr;
            if (outWrote != nullptr) *outWrote = want.sctlr;
            if (outRead != nullptr) *outRead = gotSctlr;
            return FALSE;
        }
    }

    return TRUE;
}

VOID RestoreCbRegsLocked(UINT32 cbOff, UINT32 bank, const QcomSmmuTranslateHandle &h)
{
    /* Translation off first, then restore prior table/control image (priorSctlr has M==0). */
    IoWrite32Locked(cbOff + kSmmuCbSctlr, 0u);
    SmmuBarrierSync();
    if (h.wroteActlr) {
        IoWrite32Locked(cbOff + kSmmuCbActlr, h.priorActlr);
    }
    IoWrite64Locked(cbOff + kSmmuCbTtbr0, h.priorTtbr0);
    IoWrite64Locked(cbOff + kSmmuCbTtbr1, h.priorTtbr1);
    IoWrite32Locked(cbOff + kSmmuCbTtbcr, h.priorTtbcr);
    IoWrite32Locked(cbOff + kSmmuCbTtbcr2, h.priorTtbcr2);
    IoWrite32Locked(cbOff + kSmmuCbMair0, h.priorMair0);
    IoWrite32Locked(cbOff + kSmmuCbMair1, h.priorMair1);
    if (h.wroteCbar) {
        IoWrite32Locked(SmmuCbarOff(bank), h.priorCbar);
    }
    IoWrite32Locked(SmmuCba2rOff(bank), h.priorCba2r);
    if ((h.priorSctlr & IoSmmuCbFormat::kSctlrM) == 0u) {
        IoWrite32Locked(cbOff + kSmmuCbSctlr, h.priorSctlr);
        SmmuBarrierSync();
    }
    (VOID)ClearCbFaultLocked(cbOff);
    (VOID)LocalTlbFlushLocked(cbOff, h.asid, h.tlbPollTries);
}

VOID FillGeometryLocked(QcomSmmuGeometry *out)
{
    *out = QcomSmmuGeometry{};
    out->adopted = (gState.adopted != 0u) ? TRUE : FALSE;
    out->scr0 = gState.scr0;
    out->acr = gState.acr;
    out->idr0 = gState.idr0;
    out->idr1 = gState.idr1;
    out->idr2 = gState.idr2;
    out->numSmr = gState.numSmr;
    out->numCb = gState.numCb;
    out->pages = gState.pages;
    out->cbBaseOff = gState.cbBaseOff;
    out->bypassBank = gState.bypassBank;
    out->bypassRefCount = gState.bypassRefCount;
    out->iasBits = gState.iasBits;
    out->oasBits = gState.oasBits;
    out->ubsBits = gState.ubsBits;
}

VOID FillSmrInfoLocked(UINT32 slot, QcomSmmuSmrInfo *out)
{
    const UINT32 liveSmr = IoRead32Locked(SmmuSmrOff(slot));
    const UINT32 liveS2cr = IoRead32Locked(SmmuS2crOff(slot));
    const SmrShadow &s = gState.smr[slot];
    *out = QcomSmmuSmrInfo{};
    out->slot = slot;
    out->valid = ((liveSmr & kSmmuSmrValid) != 0u) ? TRUE : FALSE;
    out->sid = (UINT16)(liveSmr & kSmmuSmrSidMask);
    out->mask = (UINT16)((liveSmr >> kSmmuSmrMaskShift) & kSmmuSmrSidMask);
    out->smr = liveSmr;
    out->s2cr = liveS2cr;
    out->cb = (UINT8)(liveS2cr & kSmmuS2crCbndxMask);
    out->owner = static_cast<QcomSmmuOwner>(s.owner);
    out->immutable = (s.immutable != 0u) ? TRUE : FALSE;
    out->attachCount = s.attachCount;
}

VOID FillCbInfoLocked(UINT32 bank, QcomSmmuCbInfo *out)
{
    const UINT32 cbOff = SmmuCbPageOff(gState.pages, bank);
    const CbShadow &c = gState.cb[bank];
    *out = QcomSmmuCbInfo{};
    out->bank = bank;
    out->cbar = IoRead32Locked(SmmuCbarOff(bank));
    out->cba2r = IoRead32Locked(SmmuCba2rOff(bank));
    out->sctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
    out->fsr = IoRead32Locked(cbOff + kSmmuCbFsr);
    out->ttbr0 = IoRead64Locked(cbOff + kSmmuCbTtbr0);
    out->owner = static_cast<QcomSmmuOwner>(c.owner);
    out->immutable = (c.immutable != 0u) ? TRUE : FALSE;
    out->refCount = c.refCount;
    out->s2crReferenced = (c.s2crReferenced != 0u) ? TRUE : FALSE;
}

} /* namespace */

/* ============================================================================================
 * Human-Readable Names
 * ============================================================================================ */

const CHAR8 *QcomSmmuOwnerName(QcomSmmuOwner owner)
{
    switch (owner) {
    case QcomSmmuOwner::Free:         return "Free";
    case QcomSmmuOwner::Bootloader:   return "Bootloader";
    case QcomSmmuOwner::Usb:          return "Usb";
    case QcomSmmuOwner::Audio:        return "Audio";
    case QcomSmmuOwner::Ufs:          return "Ufs";
    case QcomSmmuOwner::Wifi:         return "Wifi";
    case QcomSmmuOwner::Video:        return "Video";
    case QcomSmmuOwner::Dpu:          return "Dpu";
    case QcomSmmuOwner::SharedBypass: return "SharedBypass";
    case QcomSmmuOwner::Other:        return "Other";
    default:                          return "Unknown";
    }
}

const CHAR8 *QcomSmmuStatusName(QcomSmmuStatus status)
{
    switch (status) {
    case QcomSmmuStatus::Ok:                 return "Ok";
    case QcomSmmuStatus::Argument:           return "Argument";
    case QcomSmmuStatus::NoWindow:           return "NoWindow";
    case QcomSmmuStatus::UnsupportedGeom:    return "UnsupportedGeom";
    case QcomSmmuStatus::ClientPd:           return "ClientPd";
    case QcomSmmuStatus::CacheLock:          return "CacheLock";
    case QcomSmmuStatus::AddressWidth:       return "AddressWidth";
    case QcomSmmuStatus::StreamConflict:     return "StreamConflict";
    case QcomSmmuStatus::NoFreeSmr:          return "NoFreeSmr";
    case QcomSmmuStatus::NoFreeBank:         return "NoFreeBank";
    case QcomSmmuStatus::BusyBank:           return "BusyBank";
    case QcomSmmuStatus::ReadbackMismatch:   return "ReadbackMismatch";
    case QcomSmmuStatus::TlbSyncTimeout:     return "TlbSyncTimeout";
    case QcomSmmuStatus::ImmutableProtected: return "ImmutableProtected";
    case QcomSmmuStatus::InvalidHandle:      return "InvalidHandle";
    case QcomSmmuStatus::NotFound:           return "NotFound";
    default:                                 return "Unknown";
    }
}

/* ============================================================================================
 * Adopt()
 * ============================================================================================ */

QcomSmmuStatus QcomAppsSmmu::Adopt()
{
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;
    LockGuard guard(&gLock);
    return AdoptLocked();
}

/* ============================================================================================
 * AttachBypass() & DetachBypass()
 * ============================================================================================ */

QcomSmmuStatus QcomAppsSmmu::AttachBypass(const QcomSmmuBypassReq &req, QcomSmmuBypassHandle *out)
{
    if (out == nullptr) return QcomSmmuStatus::Argument;
    *out = QcomSmmuBypassHandle{};

    if (!ValidDriverOwner(req.owner)) {
        out->status = QcomSmmuStatus::Argument;
        return QcomSmmuStatus::Argument;
    }
    if (!EnsureIoReady()) {
        out->status = QcomSmmuStatus::NoWindow;
        out->failStage = QcomSmmuFailStage::Adopt;
        return QcomSmmuStatus::NoWindow;
    }

    LockGuard guard(&gLock);
    const QcomSmmuStatus adoptSt = AdoptLocked();
    if (adoptSt != QcomSmmuStatus::Ok) {
        out->status = adoptSt;
        out->failStage = QcomSmmuFailStage::Adopt;
        return adoptSt;
    }

    if (req.dmaBytes != 0ull && !QcomSmmuDmaFitsIdr2(gState.idr2, req.dmaBase, req.dmaBytes)) {
        out->status = QcomSmmuStatus::AddressWidth;
        out->failStage = QcomSmmuFailStage::Adopt;
        return QcomSmmuStatus::AddressWidth;
    }

    const UINT16 sid = (UINT16)(req.streamId & kSmmuSmrSidMask);
    const UINT16 mask = (UINT16)(req.streamMask & kSmmuSmrSidMask);

    /* 1. Scan EVERY valid SMR for ARM SMMUv2 overlap before writing anything. */
    UINT32 overlapCount = 0u;
    UINT32 firstHitSlot = kSmmuInvalidSlot;
    for (UINT32 i = 0u; i < gState.numSmr; ++i) {
        if (gState.smr[i].valid == 0u) continue;
        if (QcomSmmuStreamsOverlap(sid, mask, gState.smr[i].sid, gState.smr[i].mask)) {
            if (overlapCount == 0u) firstHitSlot = i;
            ++overlapCount;
        }
    }

    UINT32 releaseSlot = kSmmuInvalidSlot;
    if (overlapCount > 1u) {
        out->status = QcomSmmuStatus::StreamConflict;
        out->failStage = QcomSmmuFailStage::StreamCheck;
        out->conflictSlot = firstHitSlot;
        out->conflictSmr = gState.smr[firstHitSlot].smr;
        out->conflictS2cr = gState.smr[firstHitSlot].s2cr;
        return QcomSmmuStatus::StreamConflict;
    }

    if (overlapCount == 1u) {
        SmrShadow &hit = gState.smr[firstHitSlot];
        const UINT32 hitType = S2crTypeOf(hit.s2cr);
        const UINT32 hitBank = (UINT32)hit.cb;

        /* Case A: Already cleanly mapped to the shared bypass bank with the exact same (sid, mask). */
        if (hit.sid == sid && hit.mask == mask && hitType == kSmmuS2crTypeTranslate &&
            gState.bypassBank < gState.numCb && hitBank == gState.bypassBank) {
            const UINT32 cbOff = SmmuCbPageOff(gState.pages, hitBank);
            const UINT32 liveSctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
            const UINT32 liveCbar = IoRead32Locked(SmmuCbarOff(hitBank));
            const UINT32 liveCba2r = IoRead32Locked(SmmuCba2rOff(hitBank));

            if ((liveSctlr & IoSmmuCbFormat::kSctlrM) != 0u) {
                if (req.keepIfTranslating) {
                    out->active = TRUE;
                    out->owner = req.owner;
                    out->slot = firstHitSlot;
                    out->bank = hitBank;
                    out->streamId = sid;
                    out->streamMask = mask;
                    out->keptFirmware = TRUE;
                    out->smr = IoRead32Locked(SmmuSmrOff(firstHitSlot));
                    out->s2cr = IoRead32Locked(SmmuS2crOff(firstHitSlot));
                    out->status = QcomSmmuStatus::Ok;
                    return QcomSmmuStatus::Ok;
                }
                out->status = QcomSmmuStatus::BusyBank;
                out->failStage = QcomSmmuFailStage::PrepareBypassBank;
                return QcomSmmuStatus::BusyBank;
            }
            if (!IsCleanBypassBankState(liveSctlr, liveCbar, liveCba2r)) {
                out->status = QcomSmmuStatus::BusyBank;
                out->failStage = QcomSmmuFailStage::PrepareBypassBank;
                return QcomSmmuStatus::BusyBank;
            }

            hit.attachCount++;
            gState.cb[hitBank].refCount++;
            gState.bypassRefCount++;

            out->active = TRUE;
            out->owner = req.owner;
            out->slot = firstHitSlot;
            out->bank = hitBank;
            out->streamId = sid;
            out->streamMask = mask;
            out->reused = TRUE;
            out->bankWasReady = TRUE;
            out->smr = hit.smr;
            out->s2cr = hit.s2cr;
            out->status = QcomSmmuStatus::Ok;
            return QcomSmmuStatus::Ok;
        }

        /* Case B: Caller asked to preserve a live firmware translating stream (USB / Audio). */
        if (req.keepIfTranslating && hitType == kSmmuS2crTypeTranslate && hitBank < gState.numCb) {
            const UINT32 cbOff = SmmuCbPageOff(gState.pages, hitBank);
            if ((IoRead32Locked(cbOff + kSmmuCbSctlr) & IoSmmuCbFormat::kSctlrM) != 0u) {
                out->active = TRUE;
                out->owner = req.owner;
                out->slot = firstHitSlot;
                out->bank = hitBank;
                out->streamId = sid;
                out->streamMask = mask;
                out->keptFirmware = TRUE;
                out->smr = IoRead32Locked(SmmuSmrOff(firstHitSlot));
                out->s2cr = IoRead32Locked(SmmuS2crOff(firstHitSlot));
                out->status = QcomSmmuStatus::Ok;
                return QcomSmmuStatus::Ok;
            }
        }

        /* Case B2: Caller asked to preserve a live firmware non-translating bypass stream (e.g.
         * SM8250 UEFI USB0 slot=5 -> cb=5 with SCTLR.M=0, CBAR.TYPE=S1_TRANS_S2_BYPASS, VMID=0,
         * often shared across multiple bootloader SMRs). Requires full stream coverage, Bootloader
         * ownership on the SMR and Bootloader/SharedBypass ownership on the CB, and verified live
         * S1-disabled / S2-bypass CB state; performs zero hardware writes. */
        if (req.keepIfFirmwareBypass && hit.owner == (UINT8)QcomSmmuOwner::Bootloader &&
            hitType == kSmmuS2crTypeTranslate && hitBank < gState.numCb &&
            (gState.cb[hitBank].owner == (UINT8)QcomSmmuOwner::Bootloader ||
             gState.cb[hitBank].owner == (UINT8)QcomSmmuOwner::SharedBypass) &&
            QcomSmmuStreamCovers(hit.sid, hit.mask, sid, mask)) {
            const UINT32 cbOff = SmmuCbPageOff(gState.pages, hitBank);
            const UINT32 liveSctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
            const UINT32 liveCbar = IoRead32Locked(SmmuCbarOff(hitBank));
            if (IsFirmwareBypassBankState(liveSctlr, liveCbar)) {
                out->active = TRUE;
                out->owner = req.owner;
                out->slot = firstHitSlot;
                out->bank = hitBank;
                out->streamId = sid;
                out->streamMask = mask;
                out->keptFirmware = TRUE;
                out->bankWasReady = TRUE;
                out->smr = IoRead32Locked(SmmuSmrOff(firstHitSlot));
                out->s2cr = IoRead32Locked(SmmuS2crOff(firstHitSlot));
                out->status = QcomSmmuStatus::Ok;
                return QcomSmmuStatus::Ok;
            }
        }

        /* Case C: Quiesced exact firmware SMR release (UFS 0x00E0 case). Never touches mask != 0
         * or any non-Bootloader owner; respects R2 immutable unless explicitly forced by caller. */
        if (req.allowReleaseFirmwareExact && mask == 0u && hit.mask == 0u && hit.sid == sid &&
            hit.owner == (UINT8)QcomSmmuOwner::Bootloader) {
            if (hit.immutable != 0u && !req.forceQuiescedFirmwareRelease) {
                out->status = QcomSmmuStatus::ImmutableProtected;
                out->failStage = QcomSmmuFailStage::StreamCheck;
                out->conflictSlot = firstHitSlot;
                out->conflictSmr = hit.smr;
                out->conflictS2cr = hit.s2cr;
                return QcomSmmuStatus::ImmutableProtected;
            }
            releaseSlot = firstHitSlot;
        } else {
            out->status = QcomSmmuStatus::StreamConflict;
            out->failStage = QcomSmmuFailStage::StreamCheck;
            out->conflictSlot = firstHitSlot;
            out->conflictSmr = hit.smr;
            out->conflictS2cr = hit.s2cr;
            return QcomSmmuStatus::StreamConflict;
        }
    }

    /* 2. Validate or fall back the shared bypass bank (D1-2: NEVER clobber SCTLR.M == 1). */
    UINT32 bank = gState.bypassBank;
    BOOL needFallback = FALSE;
    if (bank >= gState.numCb) {
        needFallback = TRUE;
    } else {
        const UINT32 cbOff = SmmuCbPageOff(gState.pages, bank);
        const UINT32 liveSctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
        if ((liveSctlr & IoSmmuCbFormat::kSctlrM) != 0u) {
            gState.cb[bank].sctlr = liveSctlr;
            gState.cb[bank].immutable = 1u;
            gState.cb[bank].owner = (UINT8)QcomSmmuOwner::Bootloader;
            needFallback = TRUE;
        }
    }

    if (needFallback) {
        UINT32 found = kSmmuInvalidBank;
        const UINT32 start =
            (bank < gState.numCb && bank > 0u) ? (bank - 1u) : (gState.numCb - 1u);
        for (UINT32 n = start + 1u; n > 0u; --n) {
            const UINT32 cand = n - 1u;
            if (cand == bank) continue;
            if (!CbAllocatableLocked(cand)) continue;
            found = cand;
            break;
        }
        if (found == kSmmuInvalidBank) {
            out->status = QcomSmmuStatus::BusyBank;
            out->failStage = QcomSmmuFailStage::PrepareBypassBank;
            return QcomSmmuStatus::BusyBank;
        }
        gState.bypassBank = found;
        gState.bypassRefCount = 0u;
        gState.cb[found].owner = (UINT8)QcomSmmuOwner::SharedBypass;
        bank = found;
    }

    /* 3. Pick SMR slot before issuing any hardware writes. */
    const UINT32 slot =
        (releaseSlot != kSmmuInvalidSlot) ? releaseSlot : AllocFreeSmrLocked(req.preferHighSmr);
    if (slot == kSmmuInvalidSlot) {
        out->status = QcomSmmuStatus::NoFreeSmr;
        out->failStage = QcomSmmuFailStage::AllocSmr;
        return QcomSmmuStatus::NoFreeSmr;
    }

    const QcomSmmuStatus cacheLockSt = ClearCacheLockIfNeededLocked(req.clearCacheLockIfSet);
    if (cacheLockSt != QcomSmmuStatus::Ok) {
        out->status = cacheLockSt;
        out->failStage = QcomSmmuFailStage::Adopt;
        return cacheLockSt;
    }

    /* 4. Prepare bypass bank if not already in clean bypass state (SCTLR=0, CBA2R=1, CBAR=0x10000). */
    const UINT32 cbOff = SmmuCbPageOff(gState.pages, bank);
    const UINT32 curSctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
    const UINT32 curCbar = IoRead32Locked(SmmuCbarOff(bank));
    const UINT32 curCba2r = IoRead32Locked(SmmuCba2rOff(bank));
    if ((curSctlr & IoSmmuCbFormat::kSctlrM) != 0u) {
        out->status = QcomSmmuStatus::BusyBank;
        out->failStage = QcomSmmuFailStage::PrepareBypassBank;
        return QcomSmmuStatus::BusyBank;
    }

    const BOOL bankReady = IsCleanBypassBankState(curSctlr, curCbar, curCba2r);
    if (!bankReady && gState.bypassRefCount > 0u) {
        out->status = QcomSmmuStatus::BusyBank;
        out->failStage = QcomSmmuFailStage::PrepareBypassBank;
        return QcomSmmuStatus::BusyBank;
    }

    BOOL wroteBank = FALSE;
    auto rollbackBypassBank = [&]() {
        if (!wroteBank || gState.bypassRefCount != 0u) return;
        IoWrite32Locked(SmmuCbarOff(bank), curCbar);
        IoWrite32Locked(SmmuCba2rOff(bank), curCba2r);
        IoWrite32Locked(cbOff + kSmmuCbSctlr, curSctlr);
        SmmuBarrierSync();
        gState.cb[bank].cbar = curCbar;
        gState.cb[bank].cba2r = curCba2r;
        gState.cb[bank].sctlr = curSctlr;
    };

    if (!bankReady) {
        wroteBank = TRUE;
        IoWrite32Locked(cbOff + kSmmuCbSctlr, 0u);
        SmmuBarrierSync();
        IoWrite32Locked(SmmuCba2rOff(bank), IoSmmuCbFormat::kCba2rVa64);
        IoWrite32Locked(SmmuCbarOff(bank), IoSmmuCbFormat::kCbarBypass);

        const UINT32 rbSctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
        const UINT32 rbCba2r = IoRead32Locked(SmmuCba2rOff(bank));
        const UINT32 rbCbar = IoRead32Locked(SmmuCbarOff(bank));
        if (rbSctlr != 0u || rbCba2r != IoSmmuCbFormat::kCba2rVa64 ||
            rbCbar != IoSmmuCbFormat::kCbarBypass) {
            rollbackBypassBank();
            out->status = QcomSmmuStatus::ReadbackMismatch;
            out->failStage = QcomSmmuFailStage::PrepareBypassBank;
            if (rbSctlr != 0u) {
                out->failReg = QcomSmmuCbReg::Sctlr;
                out->wroteVal = 0u;
                out->readVal = rbSctlr;
            } else if (rbCba2r != IoSmmuCbFormat::kCba2rVa64) {
                out->failReg = QcomSmmuCbReg::Cba2r;
                out->wroteVal = IoSmmuCbFormat::kCba2rVa64;
                out->readVal = rbCba2r;
            } else {
                out->failReg = QcomSmmuCbReg::Cbar;
                out->wroteVal = IoSmmuCbFormat::kCbarBypass;
                out->readVal = rbCbar;
            }
            return QcomSmmuStatus::ReadbackMismatch;
        }
        gState.cb[bank].sctlr = 0u;
        gState.cb[bank].cba2r = IoSmmuCbFormat::kCba2rVa64;
        gState.cb[bank].cbar = IoSmmuCbFormat::kCbarBypass;
    }

    /* 5. If releasing a stale exact Bootloader SMR, disable it first (with full sync). */
    UINT32 savedSmr = IoRead32Locked(SmmuSmrOff(slot));
    UINT32 savedS2cr = IoRead32Locked(SmmuS2crOff(slot));
    if (releaseSlot != kSmmuInvalidSlot) {
        const UINT32 oldS2cr = gState.smr[releaseSlot].s2cr;
        const UINT32 oldBank = (UINT32)gState.smr[releaseSlot].cb;
        IoWrite32Locked(SmmuSmrOff(releaseSlot), savedSmr & ~kSmmuSmrValid);
        SmmuBarrierSync();
        const UINT32 clearedSmr = IoRead32Locked(SmmuSmrOff(releaseSlot));
        if ((clearedSmr & kSmmuSmrValid) != 0u) {
            rollbackBypassBank();
            out->status = QcomSmmuStatus::ReadbackMismatch;
            out->failStage = QcomSmmuFailStage::WriteSmr;
            out->failReg = QcomSmmuCbReg::Smr;
            out->wroteVal = savedSmr & ~kSmmuSmrValid;
            out->readVal = clearedSmr;
            return QcomSmmuStatus::ReadbackMismatch;
        }
        if (S2crTypeOf(oldS2cr) == kSmmuS2crTypeTranslate && oldBank < gState.numCb &&
            gState.cb[oldBank].refCount > 0u) {
            gState.cb[oldBank].refCount--;
            if (oldBank == gState.bypassBank && gState.bypassRefCount > 0u) {
                gState.bypassRefCount--;
            }
        }
        gState.smr[releaseSlot].valid = 0u;
        gState.smr[releaseSlot].immutable = 0u;
        gState.smr[releaseSlot].owner = (UINT8)QcomSmmuOwner::Free;
        gState.smr[releaseSlot].attachCount = 0u;
        gState.smr[releaseSlot].smr = clearedSmr;
        /* Never resurrect the stale firmware mapping on rollback or DetachBypass. */
        savedSmr = 0u;
        savedS2cr = 0u;
    }

    /* 6. Install route: S2CR FIRST (TYPE=TRANSLATE -> bypassBank), readback; then SMR, readback. */
    const UINT32 wantS2cr = (kSmmuS2crTypeTranslate << kSmmuS2crTypeShift) |
                            ((req.s2crShcfg & kSmmuS2crShcfgMask) << kSmmuS2crShcfgShift) |
                            (bank & kSmmuS2crCbndxMask);
    const UINT32 wantSmr =
        kSmmuSmrValid | ((UINT32)mask << kSmmuSmrMaskShift) | (UINT32)sid;

    IoWrite32Locked(SmmuS2crOff(slot), wantS2cr);
    const UINT32 gotS2cr = IoRead32Locked(SmmuS2crOff(slot));
    if (gotS2cr != wantS2cr) {
        IoWrite32Locked(SmmuS2crOff(slot), savedS2cr);
        rollbackBypassBank();
        out->status = QcomSmmuStatus::ReadbackMismatch;
        out->failStage = QcomSmmuFailStage::WriteS2cr;
        out->failReg = QcomSmmuCbReg::S2cr;
        out->wroteVal = wantS2cr;
        out->readVal = gotS2cr;
        return QcomSmmuStatus::ReadbackMismatch;
    }

    IoWrite32Locked(SmmuSmrOff(slot), wantSmr);
    SmmuBarrierSync();
    const UINT32 gotSmr = IoRead32Locked(SmmuSmrOff(slot));
    if (gotSmr != wantSmr) {
        IoWrite32Locked(SmmuSmrOff(slot), 0u);
        SmmuBarrierSync();
        IoWrite32Locked(SmmuS2crOff(slot), savedS2cr);
        rollbackBypassBank();
        out->status = QcomSmmuStatus::ReadbackMismatch;
        out->failStage = QcomSmmuFailStage::WriteSmr;
        out->failReg = QcomSmmuCbReg::Smr;
        out->wroteVal = wantSmr;
        out->readVal = gotSmr;
        return QcomSmmuStatus::ReadbackMismatch;
    }

    /* 7. Commit shadow state & populate handle. */
    SmrShadow &s = gState.smr[slot];
    s.smr = wantSmr;
    s.s2cr = wantS2cr;
    s.sid = sid;
    s.mask = mask;
    s.cb = (UINT8)bank;
    s.valid = 1u;
    s.owner = (UINT8)req.owner;
    s.immutable = 0u;
    s.attachCount = 1u;

    gState.cb[bank].refCount++;
    gState.bypassRefCount++;

    out->active = TRUE;
    out->owner = req.owner;
    out->slot = slot;
    out->bank = bank;
    out->streamId = sid;
    out->streamMask = mask;
    out->reused = FALSE;
    out->keptFirmware = FALSE;
    out->releasedFirmwareExact = (releaseSlot != kSmmuInvalidSlot) ? TRUE : FALSE;
    out->bankWasReady = bankReady;
    out->wroteBank = wroteBank;
    out->createdSmr = TRUE;
    out->smr = gotSmr;
    out->s2cr = gotS2cr;
    out->savedSmr = savedSmr;
    out->savedS2cr = savedS2cr;
    out->savedBankSctlr = curSctlr;
    out->savedBankCba2r = curCba2r;
    out->savedBankCbar = curCbar;
    out->status = QcomSmmuStatus::Ok;
    return QcomSmmuStatus::Ok;
}

QcomSmmuStatus QcomAppsSmmu::DetachBypass(QcomSmmuBypassHandle *h)
{
    if (h == nullptr || !h->active) return QcomSmmuStatus::InvalidHandle;
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;

    LockGuard guard(&gLock);
    if (gState.adopted == 0u || h->slot >= gState.numSmr || h->bank >= gState.numCb) {
        return QcomSmmuStatus::InvalidHandle;
    }

    if (h->keptFirmware) {
        h->active = FALSE;
        return QcomSmmuStatus::Ok;
    }

    SmrShadow &s = gState.smr[h->slot];
    if (s.valid == 0u || s.attachCount == 0u) return QcomSmmuStatus::InvalidHandle;
    if (!h->reused && s.owner != (UINT8)h->owner) return QcomSmmuStatus::InvalidHandle;

    s.attachCount--;
    if (gState.cb[h->bank].refCount > 0u) gState.cb[h->bank].refCount--;
    if (h->bank == gState.bypassBank && gState.bypassRefCount > 0u) {
        gState.bypassRefCount--;
    }

    /* Tear down SMR -> S2CR only when no other handle shares this SMR slot. */
    if (s.attachCount == 0u && h->createdSmr) {
        IoWrite32Locked(SmmuSmrOff(h->slot), 0u);
        SmmuBarrierSync();
        IoWrite32Locked(SmmuS2crOff(h->slot), h->savedS2cr);
        if ((h->savedSmr & kSmmuSmrValid) == 0u && h->savedSmr != 0u) {
            IoWrite32Locked(SmmuSmrOff(h->slot), h->savedSmr);
            SmmuBarrierSync();
        }
        s.valid = 0u;
        s.owner = (UINT8)QcomSmmuOwner::Free;
        s.smr = h->savedSmr;
        s.s2cr = h->savedS2cr;
        s.sid = 0u;
        s.mask = 0u;
        s.cb = 0u;
        s.immutable = 0u;
    }

    /* Leave shared bypass bank intact whenever ANY other stream still shares it! */
    if (h->bank == gState.bypassBank && gState.bypassRefCount == 0u && h->wroteBank) {
        const UINT32 cbOff = SmmuCbPageOff(gState.pages, h->bank);
        if ((h->savedBankSctlr & IoSmmuCbFormat::kSctlrM) == 0u) {
            IoWrite32Locked(SmmuCbarOff(h->bank), h->savedBankCbar);
            IoWrite32Locked(SmmuCba2rOff(h->bank), h->savedBankCba2r);
            IoWrite32Locked(cbOff + kSmmuCbSctlr, h->savedBankSctlr);
            SmmuBarrierSync();
            gState.cb[h->bank].cbar = h->savedBankCbar;
            gState.cb[h->bank].cba2r = h->savedBankCba2r;
            gState.cb[h->bank].sctlr = h->savedBankSctlr;
        }
    }

    h->active = FALSE;
    return QcomSmmuStatus::Ok;
}

/* ============================================================================================
 * CreateTranslateDomain() & DestroyTranslateDomain()
 * ============================================================================================ */

QcomSmmuStatus QcomAppsSmmu::CreateTranslateDomain(const QcomSmmuTranslateReq &req,
                                                   QcomSmmuTranslateHandle *out)
{
    if (out == nullptr) return QcomSmmuStatus::Argument;
    *out = QcomSmmuTranslateHandle{};

    if (!ValidDriverOwner(req.owner) || req.rootPa == 0ull || (req.rootPa & ~kPaMask) != 0ull) {
        out->status = QcomSmmuStatus::Argument;
        return QcomSmmuStatus::Argument;
    }
    if (!EnsureIoReady()) {
        out->status = QcomSmmuStatus::NoWindow;
        out->failStage = QcomSmmuFailStage::Adopt;
        return QcomSmmuStatus::NoWindow;
    }

    LockGuard guard(&gLock);
    const QcomSmmuStatus adoptSt = AdoptLocked();
    if (adoptSt != QcomSmmuStatus::Ok) {
        out->status = adoptSt;
        out->failStage = QcomSmmuFailStage::Adopt;
        return adoptSt;
    }

    const UINT16 sid = (UINT16)(req.streamId & kSmmuSmrSidMask);
    const UINT16 mask = (UINT16)(req.streamMask & kSmmuSmrSidMask);

    /* 1. Check ALL valid SMRs for overlap. */
    UINT32 overlapCount = 0u;
    UINT32 firstHitSlot = kSmmuInvalidSlot;
    for (UINT32 i = 0u; i < gState.numSmr; ++i) {
        if (gState.smr[i].valid == 0u) continue;
        if (QcomSmmuStreamsOverlap(sid, mask, gState.smr[i].sid, gState.smr[i].mask)) {
            if (overlapCount == 0u) firstHitSlot = i;
            ++overlapCount;
        }
    }

    BOOL adoptedExisting = FALSE;
    UINT32 slot = kSmmuInvalidSlot;
    UINT32 bank = kSmmuInvalidBank;

    if (overlapCount > 0u) {
        if (overlapCount == 1u && req.adoptExistingIfNonTranslating) {
            const SmrShadow &hit = gState.smr[firstHitSlot];
            const UINT32 hitBank = (UINT32)hit.cb;
            const BOOL exclusiveNonBypass =
                (S2crTypeOf(hit.s2cr) == kSmmuS2crTypeTranslate && hitBank < gState.numCb &&
                 hitBank != gState.bypassBank && gState.cb[hitBank].refCount == 1u &&
                 gState.cb[hitBank].immutable == 0u)
                    ? TRUE
                    : FALSE;
            if (hit.owner == (UINT8)QcomSmmuOwner::Bootloader && hit.immutable == 0u &&
                exclusiveNonBypass) {
                const UINT32 cbOff = SmmuCbPageOff(gState.pages, hitBank);
                const UINT32 liveSctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
                const UINT32 liveCbar = IoRead32Locked(SmmuCbarOff(hitBank));
                if ((liveSctlr & IoSmmuCbFormat::kSctlrM) == 0u &&
                    CbarTypeOf(liveCbar) == kSmmuCbarTypeS1TransS2Bypass) {
                    adoptedExisting = TRUE;
                    slot = firstHitSlot;
                    bank = hitBank;
                }
            }
        }
        if (!adoptedExisting) {
            out->status = QcomSmmuStatus::StreamConflict;
            out->failStage = QcomSmmuFailStage::StreamCheck;
            out->conflictSlot = firstHitSlot;
            out->conflictSmr = gState.smr[firstHitSlot].smr;
            out->conflictS2cr = gState.smr[firstHitSlot].s2cr;
            return QcomSmmuStatus::StreamConflict;
        }
    }

    /* 2. Allocate fresh (slot, bank) if not adopting an existing warm-boot bank. */
    if (!adoptedExisting) {
        slot = AllocFreeSmrLocked(req.preferHighSmr);
        if (slot == kSmmuInvalidSlot) {
            out->status = QcomSmmuStatus::NoFreeSmr;
            out->failStage = QcomSmmuFailStage::AllocSmr;
            return QcomSmmuStatus::NoFreeSmr;
        }
        bank = AllocFreeCbLocked(req.preferHighBank);
        if (bank == kSmmuInvalidBank) {
            out->status = QcomSmmuStatus::NoFreeBank;
            out->failStage = QcomSmmuFailStage::AllocBank;
            return QcomSmmuStatus::NoFreeBank;
        }
    }

    const QcomSmmuStatus cacheLockSt = ClearCacheLockIfNeededLocked(req.clearCacheLockIfSet);
    if (cacheLockSt != QcomSmmuStatus::Ok) {
        out->status = cacheLockSt;
        out->failStage = QcomSmmuFailStage::Adopt;
        return cacheLockSt;
    }

    /* 3. Snapshot prior registers for atomic rollback and DestroyTranslateDomain(). */
    const UINT32 cbOff = SmmuCbPageOff(gState.pages, bank);
    const UINT16 asid = (req.asid != 0u) ? req.asid : (UINT16)bank;
    const UINT32 pollTries =
        (req.tlbPollTries != 0u) ? req.tlbPollTries : kAppsSmmuDefaultTlbPollTries;

    QcomSmmuTranslateHandle h{};
    h.owner = req.owner;
    h.slot = slot;
    h.bank = bank;
    h.asid = asid;
    h.streamId = sid;
    h.streamMask = mask;
    h.cbPageOff = cbOff;
    h.tlbPollTries = pollTries;
    h.adoptedExisting = adoptedExisting;

    h.priorSmr = IoRead32Locked(SmmuSmrOff(slot));
    h.priorS2cr = IoRead32Locked(SmmuS2crOff(slot));
    h.priorSctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
    h.priorActlr = IoRead32Locked(cbOff + kSmmuCbActlr);
    h.priorCbar = IoRead32Locked(SmmuCbarOff(bank));
    h.priorCba2r = IoRead32Locked(SmmuCba2rOff(bank));
    h.priorTtbcr2 = IoRead32Locked(cbOff + kSmmuCbTtbcr2);
    h.priorTtbcr = IoRead32Locked(cbOff + kSmmuCbTtbcr);
    h.priorTtbr0 = IoRead64Locked(cbOff + kSmmuCbTtbr0);
    h.priorTtbr1 = IoRead64Locked(cbOff + kSmmuCbTtbr1);
    h.priorMair0 = IoRead32Locked(cbOff + kSmmuCbMair0);
    h.priorMair1 = IoRead32Locked(cbOff + kSmmuCbMair1);

    /* Defensive check: priorSctlr must never have M==1 here. */
    if ((h.priorSctlr & IoSmmuCbFormat::kSctlrM) != 0u) {
        out->status = QcomSmmuStatus::BusyBank;
        out->failStage = QcomSmmuFailStage::AllocBank;
        return QcomSmmuStatus::BusyBank;
    }

    const UINT64 wantTtbr0 = IoSmmuCbFormat::MakeTtbr0(asid, req.rootPa);
    const UINT64 wantTtbr1 = ((UINT64)asid << 48u);
    const UINT32 expectedCbar = adoptedExisting ? h.priorCbar : req.cbar;

    CbVerifySpec spec{};
    spec.cba2r = req.cba2r;
    spec.cbar = expectedCbar;
    spec.cbarMask = (req.cbarCheckMask != 0u) ? req.cbarCheckMask : kSmmuCbarTypeField;
    spec.ttbcr2 = req.ttbcr2;
    spec.ttbcr = req.ttbcr;
    spec.ttbcrMask =
        (req.ttbcrCheckMask != 0u) ? req.ttbcrCheckMask : IoSmmuCbFormat::kTtbcrT0szMask;
    spec.ttbr0 = wantTtbr0;
    spec.ttbr0Mask = ((req.ttbcr2 & IoSmmuCbFormat::kTtbcr2Asid16) != 0u) ? kSmmuCbTtbr0CheckMask16
                                                                          : kSmmuCbTtbr0CheckMask8;
    spec.mair0 = req.mair0;
    spec.sctlr = req.sctlr;
    spec.sctlrMask =
        (req.sctlrCheckMask != 0u) ? req.sctlrCheckMask : IoSmmuCbFormat::kSctlrCheckMask;
    spec.checkSctlr = FALSE;
    spec.requireM = ((req.sctlr & IoSmmuCbFormat::kSctlrM) != 0u) ? TRUE : FALSE;

    BOOL routeS2crWritten = FALSE;
    BOOL routeSmrWritten = FALSE;

    auto failAndRollback = [&](QcomSmmuStatus st, QcomSmmuFailStage stage, QcomSmmuCbReg reg,
                               UINT32 wrote, UINT32 read) -> QcomSmmuStatus {
        if (routeSmrWritten && !adoptedExisting) {
            IoWrite32Locked(SmmuSmrOff(slot), 0u);
            SmmuBarrierSync();
        }
        if (routeS2crWritten && !adoptedExisting) {
            IoWrite32Locked(SmmuS2crOff(slot), h.priorS2cr);
        }
        RestoreCbRegsLocked(cbOff, bank, h);
        out->status = st;
        out->failStage = stage;
        out->failReg = reg;
        out->wroteVal = wrote;
        out->readVal = read;
        out->slot = slot;
        out->bank = bank;
        out->asid = asid;
        return st;
    };

    /* 4. Program context bank with M==0 (clears dirty XBL residue such as CB72 0x1e79471a). */
    IoWrite32Locked(cbOff + kSmmuCbSctlr, 0u);
    SmmuBarrierSync();

    IoWrite32Locked(SmmuCba2rOff(bank), req.cba2r);
    if (!adoptedExisting) {
        h.wroteCbar = TRUE;
        IoWrite32Locked(SmmuCbarOff(bank), req.cbar);
    }

    /* TTBCR2/TTBCR before TTBR0/TTBR1 so ASID width and 64-bit format are active first. */
    IoWrite32Locked(cbOff + kSmmuCbTtbcr2, req.ttbcr2);
    IoWrite32Locked(cbOff + kSmmuCbTtbcr, req.ttbcr);
    IoWrite64Locked(cbOff + kSmmuCbTtbr0, wantTtbr0);
    IoWrite64Locked(cbOff + kSmmuCbTtbr1, wantTtbr1);
    IoWrite32Locked(cbOff + kSmmuCbMair0, req.mair0);
    IoWrite32Locked(cbOff + kSmmuCbMair1, req.mair1);

    /* Clear any stale fault latch before enabling translation. */
    const UINT32 preFsr = IoRead32Locked(cbOff + kSmmuCbFsr);
    if ((preFsr & kSmmuCbFsrSs) != 0u) {
        IoWrite32Locked(cbOff + kSmmuCbResume, kSmmuCbResumeTerminate);
    }
    IoWrite32Locked(cbOff + kSmmuCbFsr, kSmmuCbFsrFaultMask);

    if (req.writeActlr) {
        h.wroteActlr = TRUE;
        IoWrite32Locked(cbOff + kSmmuCbActlr, req.actlr);
    }

    /* 5. Pre-enable readback verification (validate-then-enable while M==0). */
    QcomSmmuCbReg failReg = QcomSmmuCbReg::None;
    UINT32 wroteVal = 0u;
    UINT32 readVal = 0u;
    UINT32 tolerated = 0u;
    if (!VerifyCbImageLocked(cbOff, bank, spec, &failReg, &wroteVal, &readVal, &tolerated)) {
        return failAndRollback(QcomSmmuStatus::ReadbackMismatch, QcomSmmuFailStage::PreEnableVerify,
                               failReg, wroteVal, readVal);
    }

    /* 6. Enable translation (SCTLR). */
    IoWrite32Locked(cbOff + kSmmuCbSctlr, req.sctlr);
    SmmuBarrierSync();

    /* 7. Optional MMU-500 errata 841119/826419: clear ACTLR.CPRE (BIT(1)) AFTER SCTLR.M=1. */
    if (req.clearActlrCpreAfterEnable) {
        h.wroteActlr = TRUE;
        const UINT32 curActlr = IoRead32Locked(cbOff + kSmmuCbActlr);
        IoWrite32Locked(cbOff + kSmmuCbActlr, curActlr & ~kSmmuCbActlrCpre);
    }
    h.actlrReadback = IoRead32Locked(cbOff + kSmmuCbActlr);

    /* 8. Per-bank localized TLBI + sync (never touches global GR0_TLBIALLNSNH). */
    if (LocalTlbFlushLocked(cbOff, asid, pollTries) != QcomSmmuStatus::Ok) {
        return failAndRollback(QcomSmmuStatus::TlbSyncTimeout, QcomSmmuFailStage::TlbSync,
                               QcomSmmuCbReg::None, 0u,
                               IoRead32Locked(cbOff + kSmmuCbTlbStatus));
    }

    /* 9. Post-enable authoritative readback verification (including SCTLR.M == 1). */
    spec.checkSctlr = TRUE;
    tolerated = 0u;
    if (!VerifyCbImageLocked(cbOff, bank, spec, &failReg, &wroteVal, &readVal, &tolerated)) {
        return failAndRollback(QcomSmmuStatus::ReadbackMismatch,
                               QcomSmmuFailStage::PostEnableVerify, failReg, wroteVal, readVal);
    }
    h.toleratedMask = tolerated;

    /* 10. Expose fresh stream LAST: S2CR first, readback; then SMR, readback; then local TLBI. */
    if (!adoptedExisting) {
        const UINT32 wantS2cr = (kSmmuS2crTypeTranslate << kSmmuS2crTypeShift) |
                                ((req.s2crShcfg & kSmmuS2crShcfgMask) << kSmmuS2crShcfgShift) |
                                (bank & kSmmuS2crCbndxMask);
        const UINT32 wantSmr =
            kSmmuSmrValid | ((UINT32)mask << kSmmuSmrMaskShift) | (UINT32)sid;

        routeS2crWritten = TRUE;
        IoWrite32Locked(SmmuS2crOff(slot), wantS2cr);
        const UINT32 gotS2cr = IoRead32Locked(SmmuS2crOff(slot));
        if (gotS2cr != wantS2cr) {
            return failAndRollback(QcomSmmuStatus::ReadbackMismatch, QcomSmmuFailStage::WriteS2cr,
                                   QcomSmmuCbReg::S2cr, wantS2cr, gotS2cr);
        }

        routeSmrWritten = TRUE;
        IoWrite32Locked(SmmuSmrOff(slot), wantSmr);
        SmmuBarrierSync();
        const UINT32 gotSmr = IoRead32Locked(SmmuSmrOff(slot));
        if (gotSmr != wantSmr) {
            return failAndRollback(QcomSmmuStatus::ReadbackMismatch, QcomSmmuFailStage::WriteSmr,
                                   QcomSmmuCbReg::Smr, wantSmr, gotSmr);
        }

        if (LocalTlbFlushLocked(cbOff, asid, pollTries) != QcomSmmuStatus::Ok) {
            return failAndRollback(QcomSmmuStatus::TlbSyncTimeout, QcomSmmuFailStage::TlbSync,
                                   QcomSmmuCbReg::None, 0u,
                                   IoRead32Locked(cbOff + kSmmuCbTlbStatus));
        }

        h.smr = gotSmr;
        h.s2cr = gotS2cr;
    } else {
        h.smr = IoRead32Locked(SmmuSmrOff(slot));
        h.s2cr = IoRead32Locked(SmmuS2crOff(slot));
    }

    h.cbfrsynra = IoRead32Locked(SmmuCbFrSynraOff(bank));

    /* 11. Commit shadow state and return active handle. */
    SmrShadow &smrEntry = gState.smr[slot];
    smrEntry.smr = h.smr;
    smrEntry.s2cr = h.s2cr;
    smrEntry.sid = sid;
    smrEntry.mask = mask;
    smrEntry.cb = (UINT8)bank;
    smrEntry.valid = 1u;
    smrEntry.owner = (UINT8)req.owner;
    smrEntry.immutable = 0u;
    smrEntry.attachCount = 1u;

    CbShadow &cbEntry = gState.cb[bank];
    cbEntry.cbar = IoRead32Locked(SmmuCbarOff(bank));
    cbEntry.cba2r = IoRead32Locked(SmmuCba2rOff(bank));
    cbEntry.sctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
    cbEntry.ttbr0 = wantTtbr0;
    cbEntry.owner = (UINT8)req.owner;
    cbEntry.immutable = 0u;
    cbEntry.refCount = 1u;

    h.active = TRUE;
    h.status = QcomSmmuStatus::Ok;
    *out = h;
    return QcomSmmuStatus::Ok;
}

QcomSmmuStatus QcomAppsSmmu::DestroyTranslateDomain(QcomSmmuTranslateHandle *h)
{
    if (h == nullptr || !h->active) return QcomSmmuStatus::InvalidHandle;
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;

    LockGuard guard(&gLock);
    if (gState.adopted == 0u || h->bank >= gState.numCb || h->slot >= gState.numSmr) {
        return QcomSmmuStatus::InvalidHandle;
    }
    if (gState.cb[h->bank].owner != (UINT8)h->owner ||
        gState.smr[h->slot].owner != (UINT8)h->owner) {
        return QcomSmmuStatus::InvalidHandle;
    }

    /* 1. For fresh domains, remove SMR first (dsb sy; isb), then restore/clear S2CR. */
    if (!h->adoptedExisting) {
        IoWrite32Locked(SmmuSmrOff(h->slot), 0u);
        SmmuBarrierSync();
        IoWrite32Locked(SmmuS2crOff(h->slot), h->priorS2cr);
        SmmuBarrierFull();
    }

    /* 2. Disable SCTLR, clear stalled faults, restore prior CB image, localized TLBI. */
    const UINT32 cbOff = SmmuCbPageOff(gState.pages, h->bank);
    (VOID)ClearCbFaultLocked(cbOff);
    RestoreCbRegsLocked(cbOff, h->bank, *h);

    /* 3. Update shadow state. */
    if (!h->adoptedExisting) {
        SmrShadow &s = gState.smr[h->slot];
        s.valid = 0u;
        s.owner = (UINT8)QcomSmmuOwner::Free;
        s.immutable = 0u;
        s.attachCount = 0u;
        s.smr = 0u;
        s.s2cr = h->priorS2cr;
        s.sid = 0u;
        s.mask = 0u;
        s.cb = 0u;

        CbShadow &c = gState.cb[h->bank];
        c.owner = (UINT8)QcomSmmuOwner::Free;
        c.immutable = 0u;
        c.refCount = 0u;
        c.cbar = h->priorCbar;
        c.cba2r = h->priorCba2r;
        c.sctlr = h->priorSctlr;
        c.ttbr0 = h->priorTtbr0;
    } else {
        /* Warm-boot adopted domain: route remains Bootloader's pass-through on restored bank. */
        gState.smr[h->slot].owner = (UINT8)QcomSmmuOwner::Bootloader;
        CbShadow &c = gState.cb[h->bank];
        c.owner = (UINT8)QcomSmmuOwner::Bootloader;
        c.refCount = 1u;
        c.cbar = h->priorCbar;
        c.cba2r = h->priorCba2r;
        c.sctlr = h->priorSctlr;
        c.ttbr0 = h->priorTtbr0;
    }

    h->active = FALSE;
    return QcomSmmuStatus::Ok;
}

/* ============================================================================================
 * Localized Per-Bank TLB Invalidation (Fixes D1-3)
 * ============================================================================================ */

QcomSmmuStatus QcomAppsSmmu::InvalidateDomainTlb(const QcomSmmuTranslateHandle &h)
{
    if (!h.active) return QcomSmmuStatus::InvalidHandle;
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;

    LockGuard guard(&gLock);
    if (gState.adopted == 0u || h.bank >= gState.numCb ||
        gState.cb[h.bank].owner != (UINT8)h.owner) {
        return QcomSmmuStatus::InvalidHandle;
    }

    const UINT32 cbOff = SmmuCbPageOff(gState.pages, h.bank);
    return LocalTlbFlushLocked(cbOff, h.asid, h.tlbPollTries);
}

QcomSmmuStatus QcomAppsSmmu::InvalidateDomainIova(const QcomSmmuTranslateHandle &h, UINT64 iova,
                                                  UINT64 bytes, BOOL leafOnly)
{
    if (!h.active) return QcomSmmuStatus::InvalidHandle;
    if (bytes == 0ull) return QcomSmmuStatus::Argument;
    if (iova + bytes < iova) return QcomSmmuStatus::Argument;
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;

    const UINT64 start = iova & ~kPageMask;
    const UINT64 lastByte = iova + (bytes - 1ull);
    const UINT64 endAligned = (lastByte & ~kPageMask) + kPageBytes;
    const UINT64 pageCount =
        (endAligned > start) ? ((endAligned - start) >> kPageShift) : (kAppsSmmuIovaTlbiPageThreshold + 1ull);

    LockGuard guard(&gLock);
    if (gState.adopted == 0u || h.bank >= gState.numCb ||
        gState.cb[h.bank].owner != (UINT8)h.owner) {
        return QcomSmmuStatus::InvalidHandle;
    }

    const UINT32 cbOff = SmmuCbPageOff(gState.pages, h.bank);
    if (pageCount > (UINT64)kAppsSmmuIovaTlbiPageThreshold) {
        return LocalTlbFlushLocked(cbOff, h.asid, h.tlbPollTries);
    }

    const UINT32 tlbiReg =
        cbOff + (leafOnly ? kSmmuCbS1TlbiVal : kSmmuCbS1TlbiVa);
    const UINT64 asidHigh = ((UINT64)h.asid << 48u);
    for (UINT64 p = 0ull; p < pageCount; ++p) {
        const UINT64 va = start + (p << kPageShift);
        const UINT64 operand = asidHigh | ((va >> kPageShift) & 0x00000FFFFFFFFFFFULL);
        IoWrite64Locked(tlbiReg, operand);
    }
    return PollCbTlbSyncLocked(cbOff, h.tlbPollTries);
}

/* ============================================================================================
 * Fault Diagnostics & Clearing
 * ============================================================================================ */

QcomSmmuStatus QcomAppsSmmu::ReadFaultDiag(const QcomSmmuTranslateHandle &h,
                                           QcomSmmuFaultDiag *out)
{
    if (out == nullptr) return QcomSmmuStatus::Argument;
    *out = QcomSmmuFaultDiag{};
    if (!h.active) return QcomSmmuStatus::InvalidHandle;
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;

    LockGuard guard(&gLock);
    if (gState.adopted == 0u || h.bank >= gState.numCb || h.slot >= gState.numSmr) {
        return QcomSmmuStatus::InvalidHandle;
    }

    const UINT32 cbOff = SmmuCbPageOff(gState.pages, h.bank);
    out->bank = h.bank;
    out->slot = h.slot;
    out->asid = h.asid;
    out->cbFsr = IoRead32Locked(cbOff + kSmmuCbFsr);
    out->cbFar = IoRead64Locked(cbOff + kSmmuCbFar);
    out->cbFsynr0 = IoRead32Locked(cbOff + kSmmuCbFsynr0);
    out->cbSctlr = IoRead32Locked(cbOff + kSmmuCbSctlr);
    out->cbActlr = IoRead32Locked(cbOff + kSmmuCbActlr);
    out->cbfrsynra = IoRead32Locked(SmmuCbFrSynraOff(h.bank));
    out->gr0Gfsr = IoRead32Locked(kSmmuRegGfsr);
    out->gr0Gfsynr0 = IoRead32Locked(kSmmuRegGfsynr0);
    out->gr0Gfsynr1 = IoRead32Locked(kSmmuRegGfsynr1);
    out->gr0Gfsynr2 = IoRead32Locked(kSmmuRegGfsynr2);
    out->smrVal = IoRead32Locked(SmmuSmrOff(h.slot));
    out->s2crVal = IoRead32Locked(SmmuS2crOff(h.slot));
    return QcomSmmuStatus::Ok;
}

QcomSmmuStatus QcomAppsSmmu::ClearFault(const QcomSmmuTranslateHandle &h, UINT32 *outPriorFsr)
{
    if (outPriorFsr != nullptr) *outPriorFsr = 0u;
    if (!h.active) return QcomSmmuStatus::InvalidHandle;
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;

    LockGuard guard(&gLock);
    if (gState.adopted == 0u || h.bank >= gState.numCb ||
        gState.cb[h.bank].owner != (UINT8)h.owner) {
        return QcomSmmuStatus::InvalidHandle;
    }

    const UINT32 cbOff = SmmuCbPageOff(gState.pages, h.bank);
    const UINT32 priorFsr = ClearCbFaultLocked(cbOff);
    if (outPriorFsr != nullptr) *outPriorFsr = priorFsr;
    return QcomSmmuStatus::Ok;
}

/* ============================================================================================
 * Geometry, Snapshot & Lightweight Queries (Read-Only)
 * ============================================================================================ */

QcomSmmuStatus QcomAppsSmmu::GetGeometry(QcomSmmuGeometry *out)
{
    if (out == nullptr) return QcomSmmuStatus::Argument;
    *out = QcomSmmuGeometry{};
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;

    LockGuard guard(&gLock);
    const QcomSmmuStatus st = AdoptLocked();
    if (st != QcomSmmuStatus::Ok) return st;
    FillGeometryLocked(out);
    return QcomSmmuStatus::Ok;
}

QcomSmmuStatus QcomAppsSmmu::ReadSnapshot(QcomSmmuSnapshot *out)
{
    if (out == nullptr) return QcomSmmuStatus::Argument;
    ZeroBytes(out, sizeof(*out));
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;

    LockGuard guard(&gLock);
    const QcomSmmuStatus st = AdoptLocked();
    if (st != QcomSmmuStatus::Ok) return st;

    FillGeometryLocked(&out->geom);
    out->gfsr = IoRead32Locked(kSmmuRegGfsr);
    out->gfsynr0 = IoRead32Locked(kSmmuRegGfsynr0);
    out->gfsynr1 = IoRead32Locked(kSmmuRegGfsynr1);
    out->gfsynr2 = IoRead32Locked(kSmmuRegGfsynr2);

    for (UINT32 i = 0u; i < gState.numSmr; ++i) {
        FillSmrInfoLocked(i, &out->smrs[i]);
        if (out->smrs[i].valid) out->validSmrCount++;
        if (out->smrs[i].immutable) out->immutableSmrCount++;
    }
    for (UINT32 b = 0u; b < gState.numCb; ++b) {
        FillCbInfoLocked(b, &out->cbs[b]);
        if (out->cbs[b].immutable) out->immutableCbCount++;
    }
    return QcomSmmuStatus::Ok;
}

QcomSmmuStatus QcomAppsSmmu::ReadSmrInfo(UINT32 slot, QcomSmmuSmrInfo *out)
{
    if (out == nullptr) return QcomSmmuStatus::Argument;
    *out = QcomSmmuSmrInfo{};
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;

    LockGuard guard(&gLock);
    const QcomSmmuStatus st = AdoptLocked();
    if (st != QcomSmmuStatus::Ok) return st;
    if (slot >= gState.numSmr) return QcomSmmuStatus::Argument;
    FillSmrInfoLocked(slot, out);
    return QcomSmmuStatus::Ok;
}

QcomSmmuStatus QcomAppsSmmu::ReadCbInfo(UINT32 bank, QcomSmmuCbInfo *out)
{
    if (out == nullptr) return QcomSmmuStatus::Argument;
    *out = QcomSmmuCbInfo{};
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;

    LockGuard guard(&gLock);
    const QcomSmmuStatus st = AdoptLocked();
    if (st != QcomSmmuStatus::Ok) return st;
    if (bank >= gState.numCb) return QcomSmmuStatus::Argument;
    FillCbInfoLocked(bank, out);
    return QcomSmmuStatus::Ok;
}

QcomSmmuStatus QcomAppsSmmu::FindStream(UINT16 sid, QcomSmmuSmrInfo *outSmr,
                                        QcomSmmuCbInfo *outCb)
{
    if (outSmr == nullptr) return QcomSmmuStatus::Argument;
    *outSmr = QcomSmmuSmrInfo{};
    if (outCb != nullptr) *outCb = QcomSmmuCbInfo{};
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;

    LockGuard guard(&gLock);
    const QcomSmmuStatus st = AdoptLocked();
    if (st != QcomSmmuStatus::Ok) return st;

    const UINT16 cleanSid = (UINT16)(sid & kSmmuSmrSidMask);
    for (UINT32 i = 0u; i < gState.numSmr; ++i) {
        const UINT32 liveSmr = IoRead32Locked(SmmuSmrOff(i));
        if ((liveSmr & kSmmuSmrValid) == 0u) continue;
        const UINT16 entrySid = (UINT16)(liveSmr & kSmmuSmrSidMask);
        const UINT16 entryMask = (UINT16)((liveSmr >> kSmmuSmrMaskShift) & kSmmuSmrSidMask);
        if (QcomSmmuStreamsOverlap(cleanSid, 0u, entrySid, entryMask)) {
            FillSmrInfoLocked(i, outSmr);
            if (outCb != nullptr && S2crTypeOf(outSmr->s2cr) == kSmmuS2crTypeTranslate &&
                outSmr->cb < gState.numCb) {
                FillCbInfoLocked(outSmr->cb, outCb);
            }
            return QcomSmmuStatus::Ok;
        }
    }
    return QcomSmmuStatus::NotFound;
}

QcomSmmuStatus QcomAppsSmmu::ReadReg32(UINT32 off, UINT32 *out)
{
    if (out == nullptr || (off & 3u) != 0u || off + 4u > kAppsSmmuSize) {
        return QcomSmmuStatus::Argument;
    }
    *out = 0u;
    if (!EnsureIoReady()) return QcomSmmuStatus::NoWindow;

    LockGuard guard(&gLock);
    if (!IoReadyLocked()) return QcomSmmuStatus::NoWindow;
    *out = IoRead32Locked(off);
    return QcomSmmuStatus::Ok;
}

/* ============================================================================================
 * Host Test Support (Not Compiled Into Production Kernel)
 * ============================================================================================ */

#if defined(DAGU_MMIO_HOST) || defined(DAGU_APPS_SMMU_ALLOW_TEST_IO)
QcomSmmuStatus QcomAppsSmmu::BindHostIo(const QcomAppsSmmuIo *io)
{
    LockGuard guard(&gLock);
    ZeroBytes(&gState, sizeof(gState));
    if (io == nullptr) {
        ZeroBytes(&gHostIo, sizeof(gHostIo));
        __atomic_store_n(&gHostIoBound, 0u, __ATOMIC_RELEASE);
        return QcomSmmuStatus::Ok;
    }
    if (io->rd32 == nullptr || io->wr32 == nullptr) {
        return QcomSmmuStatus::Argument;
    }
    gHostIo.ctx = io->ctx;
    gHostIo.rd32 = io->rd32;
    gHostIo.wr32 = io->wr32;
    gHostIo.rd64 = io->rd64;
    gHostIo.wr64 = io->wr64;
    __atomic_store_n(&gHostIoBound, 1u, __ATOMIC_RELEASE);
    return QcomSmmuStatus::Ok;
}

VOID QcomAppsSmmu::ResetForTest()
{
    LockGuard guard(&gLock);
    ZeroBytes(&gState, sizeof(gState));
    ZeroBytes(&gHostIo, sizeof(gHostIo));
    __atomic_store_n(&gHostIoBound, 0u, __ATOMIC_RELEASE);
}
#endif

} /* namespace dagu_qcom */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/hal/UfsController.cpp
 *
 * [Layer B] SM8250 UFSHCI transport for the single-APFS `disk0`.
 *
 * Taken over from ABL exactly the way the verified package/NativeUfs transport does it:
 *   1. the controller window is mapped uncached; CAP.NUTRS/64AS size the DMA region;
 *   2. ABL's request list is proven idle (HCS ready, no doorbell, no UIC error) and stopped,
 *      then ours is installed - the region A buffer itself, or a write-combined page of its
 *      own once enough slots exist;
 *   3. the UFS stream (SID 0x00E0) is attached to the apps-SMMU bypass bank through
 *      dagu_qcom::QcomAppsSmmu, the single authority for 0x15000000;
 *   4. the queue is started, NOP OUT proves the transport, the device is woken and LUN 0 is
 *      polled ready;
 *   5. commands run on a pool of up to 32 slots (the last one reserved for the panic writer),
 *      with GIC SPI 265 driving a hybrid wait: poll for a spin budget, then sleep on the
 *      completion interrupt and recheck the command's own doorbell bit and OCS.
 *
 * Every global in this translation unit is trivially zero- or constant-initialised (`.bss` /
 * `.data`) so the object contributes no `__mod_init_func` slot.
 *
 * Types: package/Common/types.h. Nothing here panics: a refusal returns FALSE with a static
 * reason string and the controller stays quarantined.
 */
#include "types.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
extern "C" {
#include <kern/ast.h> /* ast_pending(): no C linkage block of its own */
}
#include <machine/machine_routines.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

#include "UfsController.h"
#include "soc/Qcom/smmu/QcomAppsSmmu.h"
#include "soc/Qcom/smmu/IoSmmuPgtable.h"
#include "debug/DebugUtil.h"

namespace dagu_ufsdisk {
namespace hal {
namespace {

/* ============================================================================================
 * Controller state (trivially initialised: `.bss`/`.data` only)
 * ============================================================================================ */

struct HostState {
    UINT8 *hc;                        /* mapped controller register window (device memory) */
    IOMemoryMap *hcMap;               /* held for the life of the driver                    */
    IOBufferMemoryDescriptor *dma;    /* region A: request list + slots 0..kUfsRegionSlots-1 */
    IOBufferMemoryDescriptor *regionB;/* slots kUfsRegionSlots..kUfsSlots-1                  */
    IOBufferMemoryDescriptor *listDma;/* the request list's own write-combined page          */
    IOMemoryMap *listMap;             /* write-combined request-list page, once upgraded    */
    UINT8 *virt;                      /* region A CPU view                                  */
    UINT64 phys;                      /* region A physical base                             */
    UINT32 dmaBytes;                  /* region A size in bytes                             */
    IOLock *lock;                     /* command slot pool lock                             */
    BOOL ready;                       /* transport proven, LUN 0 answering                  */
    BOOL poisoned;                    /* a command failed in a way that forbids reuse        */
    BOOL smmuReady;                   /* the storage stream is attached                      */
    BOOL panic;                       /* panic path: poll only, last slot reserved           */
    UINT32 smmuCbOff;                 /* context-bank page offset of the storage stream      */
};

HostState gHost;

dagu_qcom::QcomSmmuBypassHandle gSmmuHandle; /* attached bypass stream (SID 0x00E0) */

/* Slot geometry, filled once at bring-up. */
CommandSlot gSlotGeom[kUfsSlots];
BOOL gListUncached;
INT8 gEntrySlot[kUfsSlots]; /* request-list entry -> slot index, -1 when unused */

/* Doorbell bits rung and not yet seen complete (read by the completion interrupt), and per
 * slot the number of completions the interrupt has seen (what a waiting command sleeps on). */
volatile UINT32 gOutstanding;
volatile UINT32 gSlotGen[kUfsSlots];

/* Pool state (under gHost.lock), plus what the log reports. */
UINT32 gSlotCount = 1;
UINT32 gSlotFree = 1;
UINT32 gSlotsBusy;
UINT32 gSlotsPeak;
UINT64 gSlotWaits;
UINT32 gSlotWaitersNow;
/* Dedicated panic-slot (slot gSlotCount - 1) serialization: normal APFS I/O on other live CPUs
 * stays on the locked pool (slots 0..gSlotCount - 2), while panic-path flushes serialize on the
 * reserved last slot without touching gHost.lock or gSlotFree. */
volatile UINT32 gPanicSlotBusy;
thread_t gPanicOwner;

struct SlotWaiter {
    SlotWaiter *next;
    int slot;
};
SlotWaiter *gWaitHead;
SlotWaiter *gWaitTail;

/* Hybrid completion wait. The verified default is `spin` (poll for the budget, then sleep on
 * the completion interrupt); the boot argument only overrides it. */
constexpr UINT32 kWaitPaced = 0;
constexpr UINT32 kWaitSpin = 1;
constexpr UINT32 kWaitSleep = 2;

UINT32 gSpinUs = kUfsDefaultSpinUs;
UINT64 gSpinTicks;
UINT32 gSpinTicksUs = ~0U;

/* Retry accounting. */
UINT64 gBusyRetries;

/* Zero copy: enabled unless `native-ufs-zero-copy=0`; `gDmaLimit` is the widest physical
 * address the storage stream can reach, 0 until bring-up succeeded. */
BOOL gZeroCopy = TRUE;
UINT64 gDmaLimit;

/* Interrupt state. */
extern "C" IOReturn armcpu_spi_attach(UINT32, bool, VOID (*)(VOID *), VOID *, UINT32 *,
                                      UINT64 *) __attribute__((weak_import));
extern "C" IOReturn armcpu_spi_mask(UINT32, bool) __attribute__((weak_import));
BOOL gIrqMode;
volatile UINT32 gIrqCount;
UINT64 gIrqSleeps;
UINT32 gWaitMode = kWaitSpin; /* boot-arg native-ufs-wait: 0 paced, 1 spin, 2 sleep */
UINT64 gWaitPauses;
UINT64 gWaitPauseTicks;
UINT64 gIrqWakes;

/* Request-list physical address when it has a page of its own (else region A's offset 0). */
UINT64 gUtrlPhys;
UINT32 gListMode; /* 0 list in region A (entry 2s), 1 own page (entry s), 2 region B as well */

/* Per-slot issue bookkeeping, so a stuck command can be named by the diagnostics. */
volatile UINT64 gSlotIssuedAt[kUfsSlots];
volatile UINT8 gSlotOpcode[kUfsSlots];
UINT64 gDirectCommands;
UINT64 gStagedCommands;

/* First-poison snapshot, written once (CAS on `latched`) so later failures cannot hide the
 * exact trigger that quarantined the transport. */
struct PoisonSnapshot {
    volatile UINT32 latched;
    UINT32 where;   /* 1 doorbell busy, 2 fatal IS, 3 timeout, 4 fatal IS while waiting,
                       5 doorbell busy before clear, 6 fatal IS before clear, 7 protocol error */
    UINT32 slot;
    UINT32 entry;
    UINT32 opcode;
    UINT32 status;
    UINT32 ocs;
    UINT32 protocol;
    UINT32 polls;
    UINT32 dbSeen;
    UINT32 isSeen;
    UINT32 dbNow;
    UINT32 isNow;
    UINT32 response;
    UINT32 residual;
    UINT64 lba;
};
PoisonSnapshot gFirstPoison;

/* Last command outcome (for the diagnostics / stats text). */
struct LastOutcome {
    UINT32 status;
    UINT32 ocs;
    UINT32 scsi;
    UINT32 sense;
    UINT32 response;
    UINT32 residual;
    UINT32 opcode;
    UINT32 lun;
    UINT32 polls;
};
LastOutcome gLast;

UINT64 gCommands;

/* ============================================================================================
 * Small helpers
 * ============================================================================================ */

VOID putBe32(UINT8 *at, UINT32 value)
{
    at[0] = static_cast<UINT8>(value >> 24);
    at[1] = static_cast<UINT8>(value >> 16);
    at[2] = static_cast<UINT8>(value >> 8);
    at[3] = static_cast<UINT8>(value);
}

UINT32 loadBe32(const UINT8 *at)
{
    return (static_cast<UINT32>(at[0]) << 24) | (static_cast<UINT32>(at[1]) << 16) |
           (static_cast<UINT32>(at[2]) << 8) | static_cast<UINT32>(at[3]);
}

UINT64 countOther(const UINT64 &value)
{
    return __atomic_load_n(&value, __ATOMIC_RELAXED);
}

UINT32 countVolatile32(const volatile UINT32 &value)
{
    return __atomic_load_n(&value, __ATOMIC_RELAXED);
}

UINT64 microsOf(UINT64 ticks)
{
    UINT64 ns = 0;
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns / 1000ULL;
}

VOID recordPoison(UINT32 where, UINT32 slot, UINT32 entry, UINT32 opcode, INT32 status, UINT32 ocs,
                  UINT32 protocol, UINT32 polls, UINT32 dbSeen, UINT32 isSeen, UINT32 dbNow,
                  UINT32 isNow, UINT32 response, UINT32 residual, UINT64 lba)
{
    if (__atomic_exchange_n(&gFirstPoison.latched, 1U, __ATOMIC_ACQ_REL) != 0U) return;
    gFirstPoison.where = where;
    gFirstPoison.slot = slot;
    gFirstPoison.entry = entry;
    gFirstPoison.opcode = opcode;
    gFirstPoison.status = static_cast<UINT32>(status);
    gFirstPoison.ocs = ocs;
    gFirstPoison.protocol = protocol;
    gFirstPoison.polls = polls;
    gFirstPoison.dbSeen = dbSeen;
    gFirstPoison.isSeen = isSeen;
    gFirstPoison.dbNow = dbNow;
    gFirstPoison.isNow = isNow;
    gFirstPoison.response = response;
    gFirstPoison.residual = residual;
    gFirstPoison.lba = lba;
}

INT32 recordTransport(INT32 status, UINT32 ocs)
{
    gLast.status = static_cast<UINT32>(status);
    gLast.ocs = ocs;
    return status;
}

} /* namespace */

/* ============================================================================================
 * MMIO
 * ============================================================================================ */

VOID mmioBarrier(VOID)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

UINT32 mmioRead(UINT32 offset)
{
    return *reinterpret_cast<volatile UINT32 *>(gHost.hc + offset);
}

VOID mmioWrite(UINT32 offset, UINT32 value)
{
    mmioBarrier();
    *reinterpret_cast<volatile UINT32 *>(gHost.hc + offset) = value;
    mmioBarrier();
}

BOOL mmioWaitFor(UINT32 offset, UINT32 mask, UINT32 wanted, UINT32 timeoutUs)
{
    UINT64 deadline = 0;
    clock_interval_to_deadline(timeoutUs, kMicrosecondScale, &deadline);
    for (;;) {
        if ((mmioRead(offset) & mask) == (wanted & mask)) return TRUE;
        if (mach_absolute_time() >= deadline) return FALSE;
        IODelay(10);
    }
}

/* ============================================================================================
 * Non-coherent DMA cache maintenance
 * ============================================================================================ */

VOID cacheCleanInvalidate(const VOID *start, UINTN length)
{
    UINTPTR address = reinterpret_cast<UINTPTR>(start) & ~UINTPTR(63);
    const UINTPTR end = reinterpret_cast<UINTPTR>(start) + length;
    for (; address < end; address += 64) {
        __asm__ volatile("dc civac, %0" ::"r"(address) : "memory");
    }
    mmioBarrier();
}

VOID cacheClean(const VOID *start, UINTN length)
{
    UINTPTR address = reinterpret_cast<UINTPTR>(start) & ~UINTPTR(63);
    const UINTPTR end = reinterpret_cast<UINTPTR>(start) + length;
    for (; address < end; address += 64) {
        __asm__ volatile("dc cvac, %0" ::"r"(address) : "memory");
    }
    mmioBarrier();
}

/* Device-owned lines must not be written back over a DMA result. Every caller invalidates
 * whole 64-byte lines of the dedicated, page-aligned DMA region or of a caller buffer whose
 * pages the device just wrote. */
VOID cacheInvalidate(const VOID *start, UINTN length)
{
    mmioBarrier();
    UINTPTR address = reinterpret_cast<UINTPTR>(start);
    const UINTPTR end = address + length;
    for (; address < end; address += 64) {
        __asm__ volatile("dc ivac, %0" ::"r"(address) : "memory");
    }
    mmioBarrier();
}

namespace {

/* ============================================================================================
 * Completion interrupt (GIC SPI 265, level, UTRCS only) and hybrid completion wait
 * ============================================================================================ */

UINT32 completionCount(UINT32 slot)
{
    return __atomic_load_n(&gSlotGen[slot], __ATOMIC_ACQUIRE);
}

BOOL isPanicSlot(UINT32 slot)
{
    return gSlotCount > 1U && slot == gSlotCount - 1U;
}

BOOL usePanicSlotPath(VOID)
{
    if (!__atomic_load_n(&gHost.panic, __ATOMIC_ACQUIRE)) return FALSE;
    if (!preemption_enabled()) return TRUE;
    return current_thread() == __atomic_load_n(&gPanicOwner, __ATOMIC_ACQUIRE);
}

BOOL interruptMode(VOID)
{
    return gIrqMode;
}

/* Between two polls of a command:
 *   - no interrupt, or this thread may not block: pace with IODelay, which spins in a
 *     non-preemptible context and blocks on a timer otherwise;
 *   - spin budget not exhausted: one WFE, which the counter's event stream ends in about a
 *     microsecond (as XNU's own spun delays do), unless the scheduler wants this CPU;
 *   - otherwise sleep until the completion interrupt bumps this slot's counter (short
 *     timeout so a lost interrupt cannot hang the caller). */
VOID waitCompletion(UINT32 slot, UINT32 seen, UINT64 started)
{
    const BOOL canBlock = preemption_enabled(); /* interrupts on and preemption level 0 */
    const BOOL preemptPending =
        canBlock && (*ast_pending() & AST_PREEMPTION) != 0;
    if (gSpinUs != gSpinTicksUs) {
        nanoseconds_to_absolutetime(static_cast<UINT64>(gSpinUs) * 1000ULL, &gSpinTicks);
        gSpinTicksUs = gSpinUs;
    }
    /* Without the interrupt, with interrupts masked or with preemption disabled the wait cannot
     * sleep; IODelay spins in exactly those contexts. Mode 0 (paced) never spins either. */
    if (!interruptMode() || !canBlock || isPanicSlot(slot) || gWaitMode == kWaitPaced) {
        IODelay(2);
        __atomic_fetch_add(&gWaitPauses, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gWaitPauseTicks, mach_absolute_time() - started, __ATOMIC_RELAXED);
        return;
    }
    if (gWaitMode != kWaitSleep && mach_absolute_time() - started < gSpinTicks && !preemptPending) {
        __builtin_arm_wfe();
        return;
    }
    assert_wait_timeout((event_t)(UINTPTR)&gSlotGen[slot], THREAD_UNINT, 1000, NSEC_PER_USEC);
    if (completionCount(slot) != seen) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    __atomic_fetch_add(&gIrqSleeps, 1, __ATOMIC_RELAXED);
    thread_block(THREAD_CONTINUE_NULL);
    if (completionCount(slot) != seen) {
        __atomic_fetch_add(&gIrqWakes, 1, __ATOMIC_RELAXED);
    }
}

VOID interruptHandler(VOID *)
{
    if ((mmioRead(kUfsRegIs) & kUfsIsUtrcs) != 0U) {
        *reinterpret_cast<volatile UINT32 *>(gHost.hc + kUfsRegIs) = kUfsIsUtrcs;
        mmioBarrier();
    }
    __atomic_add_fetch(&gIrqCount, 1, __ATOMIC_RELEASE);
    UINT32 done = __atomic_load_n(&gOutstanding, __ATOMIC_ACQUIRE) & ~mmioRead(kUfsRegUtrldbr);
    while (done) {
        const UINT32 entry = static_cast<UINT32>(__builtin_ctz(done));
        done &= done - 1U;
        const int slot = gEntrySlot[entry];
        if (slot < 0) continue;
        __atomic_add_fetch(&gSlotGen[slot], 1, __ATOMIC_RELEASE);
        thread_wakeup((event_t)(UINTPTR)&gSlotGen[slot]);
    }
}

/* Enable the controller's completion interrupt. Refused (returning with gIrqMode still FALSE)
 * when the SPI provider is not linked in or the mask cannot be cleared: the transport then
 * keeps polling, which is slower but never wrong. */
VOID enableInterrupt(VOID)
{
    if (gIrqMode) return;
    if (!&armcpu_spi_attach || !&armcpu_spi_mask) {
        LOG_WARN(TAG_UFS, UFS_CORE, "irq: SPI provider absent, polling only\n");
        return;
    }
    UINT32 mode = kWaitSpin, spinUs = 0;
    if (PE_parse_boot_argn("native-ufs-wait", &mode, sizeof(mode)) && mode <= kWaitSleep) {
        gWaitMode = mode;
    }
    if (PE_parse_boot_argn("native-ufs-spin-us", &spinUs, sizeof(spinUs))) gSpinUs = spinUs;
    if (armcpu_spi_attach(kUfsIrqGic, false, interruptHandler, nullptr, nullptr, nullptr) !=
        kIOReturnSuccess) {
        LOG_WARN(TAG_UFS, UFS_CORE, "irq: SPI %u attach refused, polling only\n", kUfsIrqGic);
        return;
    }
    mmioWrite(kUfsRegIe, kUfsIsUtrcs); /* UTRCE only: UIC completions stay polled */
    if (armcpu_spi_mask(kUfsIrqGic, false) != kIOReturnSuccess) {
        mmioWrite(kUfsRegIe, 0);
        LOG_WARN(TAG_UFS, UFS_CORE, "irq: SPI %u mask refused, polling only\n", kUfsIrqGic);
        return;
    }
    gIrqMode = TRUE;
    LOG_INFO(TAG_UFS, UFS_CORE, "irq: SPI %u up, hybrid wait spin=%uus mode=%u\n", kUfsIrqGic,
             gSpinUs, gWaitMode);
}

/* ============================================================================================
 * Slot geometry and pool
 * ============================================================================================ */

VOID slotDefine(UINT32 index, UINT8 *utrd, UINT32 entry, UINT8 *ucd, UINT64 ucdPhys, UINT8 *data,
                UINT64 dataPhys)
{
    CommandSlot &slot = gSlotGeom[index];
    slot.index = index;
    slot.entry = entry;
    slot.bit = 1U << entry;
    slot.utrd = utrd;
    slot.ucd = ucd;
    slot.data = data;
    slot.ucdPhys = ucdPhys;
    slot.dataPhys = dataPhys;
    gEntrySlot[entry] = static_cast<INT8>(index);
}

VOID clearEntrySlot(VOID)
{
    for (UINT32 entry = 0; entry < kUfsSlots; ++entry) gEntrySlot[entry] = -1;
}

/* Slots 0..count-1 of region A with the request list at its offset 0 (entry 2s). */
VOID slotGeometryRegionA(UINT32 count)
{
    clearEntrySlot();
    gListUncached = FALSE;
    for (UINT32 s = 0; s < count && s < kUfsRegionSlots; ++s) {
        slotDefine(s, gHost.virt + ufsSlotUtrdOffset(s), ufsSlotEntry(s), gHost.virt + ufsSlotUcdOffset(s),
                   gHost.phys + ufsSlotUcdOffset(s), gHost.virt + ufsSlotDataOffset(s),
                   gHost.phys + ufsSlotDataOffset(s));
    }
}

VOID slotPoolInit(UINT32 count, IOLock *lock)
{
    gSlotCount = count < 1U ? 1U : (count > kUfsSlots ? kUfsSlots : count);
    gSlotFree = gSlotCount > 1U ? (1U << (gSlotCount - 1U)) - 1U : 1U;
    gHost.lock = lock;
}

/* ============================================================================================
 * UTRD / UPIU command mechanics
 * ============================================================================================ */

struct TransferPollState {
    UINT32 polls;
    UINT32 doorbellSeen;
    UINT32 interruptSeen;
    UINT32 ocs;
};

enum class TransferEnd { Completed, Fatal, Timeout };

/* Single-slot completion policy: poll the doorbell, the interrupt status and the command's own
 * OCS. A zero doorbell alone does not prove that the command was accepted, and a command may
 * complete so fast that DB=1 is never observed, so OCS breaks the tie. On expiry the doorbell
 * and OCS are re-read once (a preemption between the two can leave a stale DB=1). No
 * resubmission: a command that did not complete quarantines its buffer, because the
 * controller may still own it even with DB=0. */
TransferEnd pollTransfer(const CommandSlot &slot, UINT64 deadline, TransferPollState *state)
{
    const UINT64 started = mach_absolute_time(); /* the spin budget is measured from here */
    for (;;) {
        ++state->polls;
        const UINT32 doorbell = (mmioRead(kUfsRegUtrldbr) & slot.bit) ? 1U : 0U;
        state->doorbellSeen |= doorbell;
        state->interruptSeen |= mmioRead(kUfsRegIs);
        if ((state->interruptSeen & kUfsIsFatalStatus) != 0U) return TransferEnd::Fatal;
        if (doorbell == 0U) {
            if (!gListUncached) {
                cacheInvalidate(reinterpret_cast<const UINT8 *>(
                                    reinterpret_cast<UINTPTR>(slot.utrd) & ~UINTPTR(63)),
                                64);
            }
            state->ocs = *reinterpret_cast<volatile UINT32 *>(slot.utrd + kUfsUtrdOcsOffset) & 0xFFU;
            if (state->ocs != kUfsUtrdDword2OcsInvalid) return TransferEnd::Completed;
        }
        if (mach_absolute_time() >= deadline) {
            const UINT32 finalDb = (mmioRead(kUfsRegUtrldbr) & slot.bit) ? 1U : 0U;
            state->doorbellSeen |= finalDb;
            state->interruptSeen |= mmioRead(kUfsRegIs);
            if ((state->interruptSeen & kUfsIsFatalStatus) != 0U) return TransferEnd::Fatal;
            if (finalDb == 0U) {
                if (!gListUncached) {
                    cacheInvalidate(reinterpret_cast<const UINT8 *>(
                                        reinterpret_cast<UINTPTR>(slot.utrd) & ~UINTPTR(63)),
                                    64);
                }
                state->ocs = *reinterpret_cast<volatile UINT32 *>(slot.utrd + kUfsUtrdOcsOffset) & 0xFFU;
                if (state->ocs != kUfsUtrdDword2OcsInvalid) return TransferEnd::Completed;
            }
            return TransferEnd::Timeout;
        }
        waitCompletion(slot.index, completionCount(slot.index), started);
    }
}

UINT8 slotOpcode(const CommandSlot &slot)
{
    return gSlotOpcode[slot.index];
}

/* Check the slot is idle before touching its command/response area: a set doorbell bit or a
 * latched fatal status means the controller may still own the slot. */
BOOL slotClearUcd(const CommandSlot &slot)
{
    if (gHost.poisoned) return FALSE;
    const UINT32 dbNow = mmioRead(kUfsRegUtrldbr);
    if ((dbNow & slot.bit) != 0U) {
        recordPoison(5, slot.index, slot.entry, slotOpcode(slot), kUfsStatusNotReady, 15, 0, 0, 0,
                     0, dbNow, mmioRead(kUfsRegIs), 0, 0, 0);
        gHost.poisoned = TRUE;
        gHost.ready = FALSE;
        LOG_ERROR(TAG_UFS, UFS_CORE, "slot %u busy before issue (db=%08x)\n", slot.index, dbNow);
        return FALSE;
    }
    const UINT32 isNow = mmioRead(kUfsRegIs);
    if ((isNow & kUfsIsFatalStatus) != 0U) {
        recordPoison(6, slot.index, slot.entry, slotOpcode(slot), kUfsStatusIoError, 15, 0, 0, 0,
                     0, dbNow, isNow, 0, 0, 0);
        gHost.poisoned = TRUE;
        gHost.ready = FALSE;
        LOG_ERROR(TAG_UFS, UFS_CORE, "controller error latched before issue (is=%08x)\n", isNow);
        return FALSE;
    }
    UINT32 *words = reinterpret_cast<UINT32 *>(slot.ucd);
    for (UINT32 index = 0; index < (kUfsPrdtOffset + kUfsPrdBytes) / 4U; ++index) words[index] = 0;
    return TRUE;
}

INT32 protocolError(UINT32 reason, const CommandSlot *slot)
{
    const UINT32 response = slot ? loadBe32(slot->ucd + kUfsRspOffset) : 0;
    const UINT32 residual = slot ? loadBe32(slot->ucd + kUfsRspOffset + 12) : 0;
    recordPoison(7, slot ? slot->index : 0xFFU, slot ? slot->entry : 0xFFU,
                 slot ? slotOpcode(*slot) : gLast.opcode, kUfsStatusIoError, gLast.ocs, reason, 0,
                 0, 0, mmioRead(kUfsRegUtrldbr), mmioRead(kUfsRegIs), response, residual, 0);
    gLast.status = static_cast<UINT32>(kUfsStatusIoError);
    gHost.ready = FALSE;
    gHost.poisoned = TRUE;
    LOG_ERROR(TAG_UFS, UFS_CORE, "protocol error %u slot=%d rsp=%08x resd=%u\n", reason,
              slot ? static_cast<int>(slot->index) : -1, response, residual);
    return recordTransport(kUfsStatusIoError, gLast.ocs);
}

/* Validate a completed response UPIU before any status byte of it is trusted. */
INT32 checkResponse(const CommandSlot &slot, UINT8 type, UINT8 lun, UINT8 tag)
{
    const UINT8 *rsp = slot.ucd + kUfsRspOffset;
    if (rsp[0] != type) return protocolError(1, &slot);
    if (rsp[3] != tag) return protocolError(2, &slot);
    if (rsp[2] != lun) return protocolError(3, &slot);
    const UINT32 length = (static_cast<UINT32>(rsp[10]) << 8) | rsp[11];
    if (rsp[8] != 0U || length > kUfsRspBytes - 32U) return protocolError(4, &slot);
    return kUfsStatusOk;
}

/* Ring the doorbell of the UPIU already placed in the slot's command descriptor. */
INT32 issueCommand(const CommandSlot &slot, UINT32 direction, UINT32 dataBytes, UINT32 timeoutUs,
                   UINT64 *deadline, UINT32 *ocs, const PrdEntry *prd, unsigned prds,
                   const VOID *buffer)
{
    *ocs = kUfsUtrdDword2OcsInvalid;
    if (prds > kUfsMaxPrds || (prds != 0U && buffer == nullptr)) return kUfsStatusBadArgument;
    if (timeoutUs == 0U || dataBytes > (prds ? kUfsXferMax : kUfsDataMax) ||
        (dataBytes & 3U) != 0U) {
        return kUfsStatusBadArgument;
    }
    if (dataBytes == 0U ? direction != kUfsDirNone
                        : (direction != kUfsDirToDevice && direction != kUfsDirFromDevice)) {
        return kUfsStatusBadArgument;
    }
    if (gHost.poisoned) return kUfsStatusNotReady;
    const UINT32 dbNow = mmioRead(kUfsRegUtrldbr);
    if ((dbNow & slot.bit) != 0U) {
        recordPoison(1, slot.index, slot.entry, slotOpcode(slot), kUfsStatusNotReady, *ocs, 0, 0, 0,
                     0, dbNow, mmioRead(kUfsRegIs), 0, 0, 0);
        gHost.poisoned = TRUE;
        gHost.ready = FALSE;
        return recordTransport(kUfsStatusNotReady, *ocs);
    }
    const UINT32 isNow = mmioRead(kUfsRegIs);
    if ((isNow & kUfsIsFatalStatus) != 0U) {
        recordPoison(2, slot.index, slot.entry, slotOpcode(slot), kUfsStatusIoError, *ocs, 0, 0, 0,
                     0, dbNow, isNow, 0, 0, 0);
        gHost.poisoned = TRUE;
        gHost.ready = FALSE;
        return recordTransport(kUfsStatusIoError, *ocs);
    }
    ++gCommands;
    UINT8 *utrd = slot.utrd;
    UINT32 *words = reinterpret_cast<UINT32 *>(utrd);
    for (UINT32 index = 0; index < kUfsUtrdDwords; ++index) words[index] = 0;
    /* The interrupt bit is only set when the handler will actually run: a command that
     * raises IS while IE is 0 would leave the status latched for the next caller. */
    const BOOL useIrq = interruptMode() && !isPanicSlot(slot.index);
    words[0] = kUfsUtrdDword0Fixed | (direction << kUfsUtrdDword0DirShift) |
               (useIrq ? kUfsUtrdDword0Irq : 0U);
    words[2] = kUfsUtrdDword2OcsInvalid;
    words[kUfsUtrdDword4UcdLo] = static_cast<UINT32>(slot.ucdPhys);
    words[kUfsUtrdDword5UcdHi] = static_cast<UINT32>(slot.ucdPhys >> 32);
    words[kUfsUtrdDword6Rsp] =
        (kUfsRspBytes >> 2) | ((kUfsRspOffset >> 2) << 16);
    const UINT32 entries = dataBytes != 0U ? (prds != 0U ? prds : 1U) : 0U;
    words[kUfsUtrdDword7Prdt] = entries | ((kUfsPrdtOffset >> 2) << 16);
    if (dataBytes != 0U) {
        UINT32 *table = reinterpret_cast<UINT32 *>(slot.ucd + kUfsPrdtOffset);
        UINT64 sum = 0;
        for (UINT32 i = 0; i < entries; ++i) {
            const UINT64 address = prds != 0U ? prd[i].addr : slot.dataPhys;
            const UINT32 bytes = prds != 0U ? prd[i].bytes : dataBytes;
            if (bytes == 0U || bytes > kUfsPrdMax || (bytes & 3U) != 0U || (address & 3U) != 0U) {
                return kUfsStatusBadArgument;
            }
            table[4U * i] = static_cast<UINT32>(address);
            table[4U * i + 1U] = static_cast<UINT32>(address >> 32);
            table[4U * i + 2U] = 0;
            table[4U * i + 3U] = bytes - 1U;
            sum += bytes;
        }
        if (sum != dataBytes) return kUfsStatusBadArgument;
    }
    if (!gListUncached) cacheCleanInvalidate(slot.utrd, kUfsUtrdBytes);
    cacheCleanInvalidate(slot.ucd, kUfsPrdtOffset + kUfsPrdBytes * (entries != 0U ? entries : 1U));
    if (dataBytes != 0U) cacheCleanInvalidate(prds != 0U ? buffer : slot.data, dataBytes);
    if (!interruptMode()) {
        /* Acknowledge a completion only; never mask error evidence here. */
        mmioWrite(kUfsRegIs, kUfsIsUtrcs);
    }
    clock_interval_to_deadline(timeoutUs, kMicrosecondScale, deadline);
    __atomic_or_fetch(&gOutstanding, slot.bit, __ATOMIC_RELEASE);
    gSlotOpcode[slot.index] = slot.ucd[slot.ucd[0] == kUpiuCommand ? 16 : 12];
    __atomic_store_n(&gSlotIssuedAt[slot.index], mach_absolute_time(), __ATOMIC_RELAXED);
    mmioWrite(kUfsRegUtrldbr, slot.bit);
    return kUfsStatusOk;
}

/* Only data the device wrote is invalidated: a write's data was cleaned to memory before the
 * doorbell and the device does not change it, while an invalidate there would drop a line the
 * CPU wrote to the caller's page while the command ran. */
INT32 awaitCommand(const CommandSlot &slot, UINT32 dataBytes, UINT64 deadline, UINT32 *ocs,
                   const VOID *buffer, UINT32 direction)
{
    TransferPollState state = {0, 0, 0, kUfsUtrdDword2OcsInvalid};
    const TransferEnd end = pollTransfer(slot, deadline, &state);
    __atomic_store_n(&gSlotIssuedAt[slot.index], 0, __ATOMIC_RELAXED);
    if (end == TransferEnd::Completed) {
        __atomic_and_fetch(&gOutstanding, ~slot.bit, __ATOMIC_RELEASE);
    }
    gLast.polls = state.polls;
    *ocs = state.ocs;
    if (end != TransferEnd::Completed) {
        const INT32 status = kUfsStatusIoError;
        recordPoison(end == TransferEnd::Timeout ? 3U : 4U, slot.index, slot.entry,
                     gSlotOpcode[slot.index], status, *ocs, 0, state.polls, state.doorbellSeen,
                     state.interruptSeen, mmioRead(kUfsRegUtrldbr), mmioRead(kUfsRegIs), 0, 0, 0);
        gHost.poisoned = TRUE;
        gHost.ready = FALSE;
        LOG_ERROR(TAG_UFS, UFS_CORE,
                  "command did not complete (%s) slot=%u op=%02x ocs=%02x db=%08x is=%08x polls=%u\n",
                  end == TransferEnd::Timeout ? "timeout" : "fatal", slot.index,
                  gSlotOpcode[slot.index], *ocs, state.doorbellSeen, state.interruptSeen,
                  state.polls);
        return recordTransport(status, *ocs);
    }
    cacheInvalidate(slot.ucd, kUfsPrdtOffset);
    if (dataBytes != 0U && direction != kUfsDirToDevice) {
        cacheInvalidate(buffer != nullptr ? buffer : slot.data, dataBytes);
    }
    gLast.response = loadBe32(slot.ucd + kUfsRspOffset);
    return recordTransport(*ocs == 0U ? kUfsStatusOk : kUfsStatusIoError, *ocs);
}

INT32 issueAndAwait(const CommandSlot &slot, UINT32 direction, UINT32 dataBytes, UINT32 timeoutUs,
                    UINT32 *ocs, const PrdEntry *prd, unsigned prds, const VOID *buffer)
{
    UINT64 deadline = 0;
    const INT32 status = issueCommand(slot, direction, dataBytes, timeoutUs, &deadline, ocs, prd,
                                      prds, buffer);
    if (status != kUfsStatusOk) return status;
    return awaitCommand(slot, dataBytes, deadline, ocs, prds != 0U ? buffer : nullptr, direction);
}

/* NOP OUT proves the transport before the SCSI layer is trusted. */
INT32 hostNop(VOID)
{
    const CommandSlot slot = gSlotGeom[0];
    if (!slotClearUcd(slot)) return kUfsStatusNotReady;
    slot.ucd[3] = 1; /* task tag 1: the sole command in flight at bring-up */
    UINT32 ocs = kUfsUtrdDword2OcsInvalid;
    INT32 status = issueAndAwait(slot, kUfsDirNone, 0, kUfsTimeoutNop, &ocs, nullptr, 0, nullptr);
    if (status != kUfsStatusOk) return status;
    status = checkResponse(slot, kUpiuNopIn, 0, 1);
    if (status != kUfsStatusOk) return status;
    const UINT8 *rsp = slot.ucd + kUfsRspOffset;
    if (rsp[10] != 0U || rsp[11] != 0U) return protocolError(4, &slot);
    if (rsp[6] != 0U || rsp[7] != 0U) return protocolError(7, &slot);
    return kUfsStatusOk;
}

/* ============================================================================================
 * DMA region, request list and SMMU routing
 * ============================================================================================ */

BOOL reachable(UINT64 phys, UINT64 bytes, BOOL wide)
{
    if (!wide && phys + bytes > 0x100000000ULL) return FALSE;
    if (!gHost.smmuReady) return FALSE;
    dagu_qcom::QcomSmmuGeometry geom{};
    if (dagu_qcom::QcomAppsSmmu::GetGeometry(&geom) != dagu_qcom::QcomSmmuStatus::Ok) return FALSE;
    return dagu_qcom::QcomSmmuDmaFitsIdr2(geom.idr2, phys, bytes) != FALSE;
}

IOBufferMemoryDescriptor *contiguous(UINT32 bytes, IOOptionBits cache, BOOL wide, BOOL checkReach,
                                     UINT8 **virt, UINT64 *phys)
{
    IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
            static_cast<IOOptionBits>(kIOMemoryMapperNone) | cache,
        bytes, 4096);
    if (!dma) return nullptr;
    IOByteCount contig = 0;
    *virt = static_cast<UINT8 *>(dma->getBytesNoCopy());
    *phys = dma->getPhysicalSegment(0, &contig, kIOMemoryMapperNone);
    if (!*virt || !*phys || (*phys & 4095ULL) != 0ULL || contig < bytes ||
        (!wide && *phys + bytes > 0x100000000ULL) ||
        (checkReach && !reachable(*phys, bytes, wide))) {
        dma->release();
        return nullptr;
    }
    bzero(*virt, bytes);
    cacheCleanInvalidate(*virt, bytes);
    return dma;
}

/* Give the request list a write-combined page of its own, so entry `s` serves slot `s` and all
 * 32 entries (not just even ones) carry commands; then add region B for slots 16..31. Any
 * refusal leaves region A's list and entries 0, 2, 4, ... in place - fewer slots, same
 * transport. */
VOID slotsUpgrade(UINT32 regionSlots, UINT32 entries, BOOL wide)
{
    if (gHost.listMap || regionSlots < 2U || entries < regionSlots) return;
    UINT8 *cached = nullptr;
    UINT64 listPhys = 0;
    IOBufferMemoryDescriptor *list =
        contiguous(kUfsListPageBytes, kIOMapWriteCombineCache, wide, TRUE, &cached, &listPhys);
    if (!list) return;
    IOMemoryMap *map = list->createMappingInTask(
        kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
    UINT8 *listVirt = map ? reinterpret_cast<UINT8 *>(map->getVirtualAddress()) : nullptr;
    if (!listVirt) {
        list->release();
        return;
    }
    for (UINT32 i = 0; i < kUfsListPageBytes; ++i) listVirt[i] = 0;
    mmioBarrier();
    /* Region A stays the slot storage; only the request list moves to its own page. */
    gHost.listDma = list;
    gHost.listMap = map;
    gUtrlPhys = listPhys;
    clearEntrySlot();
    for (UINT32 s = 0; s < regionSlots; ++s) {
        slotDefine(s, listVirt + kUfsUtrdBytes * s, s, gHost.virt + ufsSlotUcdOffset(s),
                   gHost.phys + ufsSlotUcdOffset(s), gHost.virt + ufsSlotDataOffset(s),
                   gHost.phys + ufsSlotDataOffset(s));
    }
    gListUncached = TRUE;
    UINT32 total = regionSlots;
    gListMode = 1;
    UINT8 *b = nullptr;
    UINT64 bPhys = 0;
    if (regionSlots == kUfsRegionSlots && entries >= kUfsSlots) {
        gHost.regionB = contiguous(kUfsRegionBBytes, 0, wide, TRUE, &b, &bPhys);
    }
    if (gHost.regionB) {
        for (UINT32 k = 0; k < kUfsRegionSlots; ++k) {
            slotDefine(kUfsRegionSlots + k, listVirt + kUfsUtrdBytes * (kUfsRegionSlots + k),
                       kUfsRegionSlots + k, b + k * kUfsUcdStride, bPhys + k * kUfsUcdStride,
                       b + kUfsRegionBDataOffset + k * kUfsDataMax,
                       bPhys + kUfsRegionBDataOffset + k * kUfsDataMax);
        }
        total = kUfsSlots;
        gListMode = 2;
    }
    slotPoolInit(total, gHost.lock);
    LOG_INFO(TAG_UFS, UFS_CORE, "request list on its own page: %u slots (mode %u)\n", total,
             gListMode);
}

/* ABL leaves the controller running its own request list. Prove that list idle, then stop it -
 * a takeover that overwrote UTRLBA with a request still outstanding would leave the controller
 * writing through an address nobody owns. */
BOOL stopLegacyQueue(const CHAR8 **why)
{
    if ((mmioRead(kUfsRegHce) & kUfsHceUec) == 0U ||
        (mmioRead(kUfsRegHcs) & kUfsHcsReadyMask) != kUfsHcsReadyMask) {
        gLast.status = static_cast<UINT32>(kUfsStatusNotReady);
        *why = "controller not ready for takeover";
        return FALSE;
    }
    if (mmioRead(kUfsRegUtrldbr) != 0U || mmioRead(kUfsRegUtmrldbr) != 0U) {
        gLast.status = static_cast<UINT32>(kUfsStatusNotReady);
        *why = "firmware request outstanding";
        return FALSE;
    }
    if ((mmioRead(kUfsRegIs) & kUfsIsFatalStatus) != 0U) {
        gLast.status = static_cast<UINT32>(kUfsStatusIoError);
        *why = "firmware controller error";
        return FALSE;
    }
    /* Interrupts off, then release the task-management list and confirm the controller dropped
     * it before UTRLBA is replaced: a takeover over a live list would leave ABL's descriptors
     * being walked through our buffer. UTRLBA itself is rewritten by startQueue(). */
    mmioWrite(kUfsRegIe, 0);
    mmioWrite(kUfsRegUtmrlba, 0);
    if (!mmioWaitFor(kUfsRegUtmrlba, 1U, 0U, 100000U)) {
        gLast.status = static_cast<UINT32>(kUfsStatusNotReady);
        *why = "request list stop";
        return FALSE;
    }
    return TRUE;
}

BOOL startQueue(const CHAR8 **why)
{
    const UINT64 list = gUtrlPhys != 0U ? gUtrlPhys : gHost.phys;
    mmioWrite(kUfsRegUtrlba, static_cast<UINT32>(list));
    mmioWrite(kUfsRegUtrlbau, static_cast<UINT32>(list >> 32));
    if (mmioRead(kUfsRegUtrlba) != static_cast<UINT32>(list) ||
        mmioRead(kUfsRegUtrlbau) != static_cast<UINT32>(list >> 32)) {
        gLast.status = static_cast<UINT32>(kUfsStatusIoError);
        *why = "request list address";
        return FALSE;
    }
    /* Preserve any latched status; the transport proves itself with NOP OUT afterwards. */
    mmioWrite(kUfsRegIs, mmioRead(kUfsRegIs));
    /* Start the queues the way the verified transport does: UTMRLBA bit 0 is the run/stop bit on
     * this firmware and reads back, and HCS then reports both lists ready. */
    mmioWrite(kUfsRegUtmrlba, 1);
    if (!mmioWaitFor(kUfsRegUtmrlba, 1U, 1U, 100000U) ||
        !mmioWaitFor(kUfsRegHcs, kUfsHcsUtrdy | kUfsHcsUtmrdy,
                     kUfsHcsUtrdy | kUfsHcsUtmrdy, 100000U)) {
        gLast.status = static_cast<UINT32>(kUfsStatusNotReady);
        *why = "request list ready";
        return FALSE;
    }
    return TRUE;
}

UINT32 smmuRead(UINT32 offset)
{
    UINT32 value = 0;
    (VOID)dagu_qcom::QcomAppsSmmu::ReadReg32(offset, &value);
    return value;
}

/* Attach the UFS stream to the apps-SMMU bypass bank. On dagu the firmware leaves the UFS
 * stream on a context bank of its choosing; the queue is quiesced here, so QcomAppsSmmu
 * releases only the exact, unmasked bootloader SMR (leaving its old bank untouched) and
 * attaches onto the shared non-translating bypass bank under the single-authority lock. */
BOOL attachStorageStream(const CHAR8 **why)
{
    const dagu_qcom::QcomSmmuStatus adopt = dagu_qcom::QcomAppsSmmu::Adopt();
    if (adopt != dagu_qcom::QcomSmmuStatus::Ok) {
        *why = dagu_qcom::QcomSmmuStatusName(adopt);
        LOG_ERROR(TAG_UFS, UFS_SMMU, "apps-smmu adopt failed: %s\n", *why);
        return FALSE;
    }
    dagu_qcom::QcomSmmuGeometry geom{};
    (VOID)dagu_qcom::QcomAppsSmmu::GetGeometry(&geom);

    dagu_qcom::QcomSmmuBypassReq req{};
    req.owner = dagu_qcom::QcomSmmuOwner::Ufs;
    req.streamId = 0x00E0U; /* the UFS host's stream ID on this board */
    req.streamMask = 0U;
    req.dmaBase = gHost.phys;
    req.dmaBytes = gHost.dmaBytes;
    req.s2crShcfg = dagu_qcom::kSmmuS2crShcfgDefault;
    req.allowReleaseFirmwareExact = TRUE;
    req.forceQuiescedFirmwareRelease = TRUE;

    dagu_qcom::QcomSmmuBypassHandle handle{};
    const dagu_qcom::QcomSmmuStatus status = dagu_qcom::QcomAppsSmmu::AttachBypass(req, &handle);
    if (status != dagu_qcom::QcomSmmuStatus::Ok) {
        *why = dagu_qcom::QcomSmmuStatusName(status);
        LOG_ERROR(TAG_UFS, UFS_SMMU, "UFS stream 0x00e0 %s slot=%u smr=%08x s2cr=%08x\n", *why,
                  handle.slot, handle.smr, handle.s2cr);
        return FALSE;
    }
    gSmmuHandle = handle;
    gHost.smmuReady = TRUE;
    if (!gSmmuHandle.active) {
        *why = "SMMU bypass did not latch";
        return FALSE;
    }
    if (handle.bank < geom.numCb) {
        gHost.smmuCbOff = dagu_qcom::SmmuCbPageOff(geom.pages, handle.bank);
    }
    LOG_INFO(TAG_UFS, UFS_SMMU, "UFS stream 0x00e0 bypass slot=%u bank=%u smr=%08x s2cr=%08x\n",
             handle.slot, handle.bank, smmuRead(dagu_qcom::SmmuSmrOff(handle.slot)),
             smmuRead(dagu_qcom::SmmuS2crOff(handle.slot)));
    return TRUE;
}

/* Optional second pass-through stream (`ufsdisk-extra-stream=<sid>`): an auxiliary master that
 * needs physical (non-translated) DMA over this driver's stream group. Off by default; the
 * storage path never depends on it. */
VOID attachExtraStreamIfRequested(VOID)
{
    UINT32 stream = 0;
    if (!PE_parse_boot_argn("ufsdisk-extra-stream", &stream, sizeof(stream)) || stream == 0U) {
        return;
    }
    dagu_qcom::QcomSmmuBypassReq req{};
    req.owner = dagu_qcom::QcomSmmuOwner::Other;
    req.streamId = static_cast<UINT16>(stream);
    req.streamMask = 0U;
    req.s2crShcfg = dagu_qcom::kSmmuS2crShcfgDefault;
    dagu_qcom::QcomSmmuBypassHandle handle{};
    const dagu_qcom::QcomSmmuStatus status = dagu_qcom::QcomAppsSmmu::AttachBypass(req, &handle);
    if (status != dagu_qcom::QcomSmmuStatus::Ok) {
        LOG_WARN(TAG_UFS, UFS_SMMU, "extra stream 0x%x refused: %s\n", stream,
                 dagu_qcom::QcomSmmuStatusName(status));
        return;
    }
    LOG_INFO(TAG_UFS, UFS_SMMU, "extra stream 0x%x bypass slot=%u bank=%u\n", stream, handle.slot,
             handle.bank);
}

/* Recompute the widest physical address the storage stream can reach, from the SMMU's own
 * reported address widths (input, output and upstream; the narrowest wins) intersected with the
 * controller's 64-bit addressing capability. 0 disables zero copy. */
UINT64 computeDmaLimit(BOOL wide)
{
    UINT64 limit = wide ? ~0ULL : 0x100000000ULL;
    dagu_qcom::QcomSmmuGeometry geom{};
    const UINT32 idr2 = dagu_qcom::QcomAppsSmmu::GetGeometry(&geom) == dagu_qcom::QcomSmmuStatus::Ok
                            ? geom.idr2
                            : 0U;
    for (UINT32 shift = 0; shift <= 8U; shift += 4U) {
        const UINT32 bits = dagu_qcom::QcomSmmuAddressBits((idr2 >> shift) & dagu_qcom::kSmmuIdr2AddrMask);
        const UINT64 width = bits == 0U ? 0ULL : (bits >= 64U ? ~0ULL : (1ULL << bits));
        if (width < limit) limit = width;
    }
    return limit;
}

/* ============================================================================================
 * Bring-up
 * ============================================================================================ */

VOID failBringUp(VOID)
{
    if (gHost.regionB) {
        gHost.regionB->release();
        gHost.regionB = nullptr;
    }
    if (gHost.listMap) {
        gHost.listMap->release();
        gHost.listMap = nullptr;
    }
    if (gHost.listDma) {
        gHost.listDma->release();
        gHost.listDma = nullptr;
    }
    if (gHost.dma) {
        gHost.dma->release();
        gHost.dma = nullptr;
    }
    gHost.virt = nullptr;
    gHost.phys = 0;
    gHost.dmaBytes = 0;
    gHost.poisoned = TRUE;
    gHost.ready = FALSE;
}

BOOL deviceReady(const CHAR8 **why)
{
    /* Wake the device out of UFS-PowerDown when it answers the power-mode query with anything
     * but ACTIVE, then poll LUN 0 with TEST UNIT READY. */
    UINT32 power = 0;
    if (queryRead(kUfsQueryReadDescriptor, 0x02, &power) != kUfsStatusOk) {
        *why = "power mode query";
        return FALSE;
    }
    if ((power & 0xFFU) != 0x11U) {
        UINT8 ssu[6] = {kScsiStartStopUnit, 0, 0, 0, kScsiStartStopActive, 0};
        UINT32 scsi = 0xFFFFU;
        if (scsiCommandAnySlot(kUfsWellKnownUfsDevice, ssu, 6, kUfsDirNone, 0, 500000U, &scsi) !=
            kUfsStatusOk) {
            *why = "wake (START STOP UNIT)";
            return FALSE;
        }
        IOSleep(50);
    }
    for (UINT32 attempt = 0; attempt < 20U; ++attempt) {
        UINT8 tur[6] = {kScsiTestUnitReady, 0, 0, 0, 0, 0};
        UINT32 scsi = 0xFFFFU;
        if (scsiCommandAnySlot(0, tur, 6, kUfsDirNone, 0, kUfsTimeoutScsi, &scsi) == kUfsStatusOk) {
            enableInterrupt();
            return TRUE;
        }
        if (gHost.poisoned) break;
        IOSleep(10);
    }
    *why = "LUN 0 not ready";
    return FALSE;
}

} /* namespace */

/* ============================================================================================
 * Public HAL surface
 * ============================================================================================ */

BOOL controllerBringUp(const CHAR8 **why)
{
    const CHAR8 *reason = "";
    if (!why) why = &reason;
    if (gHost.poisoned) {
        *why = "transport quarantined";
        return FALSE;
    }
    if (gHost.ready) return TRUE;

    *why = "controller map";
    {
        IODeviceMemory *memory = IODeviceMemory::withRange(kUfsHcBase, kUfsHcSize);
        if (!memory) {
            *why = "controller window";
            return FALSE;
        }
        gHost.hcMap = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (!gHost.hcMap) {
            *why = "controller map";
            return FALSE;
        }
        gHost.hc = reinterpret_cast<UINT8 *>(gHost.hcMap->getVirtualAddress());
    }
    const UINT32 cap = mmioRead(kUfsRegCap);
    const BOOL wide = (cap & kUfsCap64As) != 0U;
    const UINT32 entries = (cap & kUfsCapNutrsMask) + 1U;
    /* With the list in region A only every other entry can serve a slot (two 32-byte entries
     * share one 64-byte cache line), so the pool is at most ceil(entries / 2). */
    UINT32 slots = (entries + 1U) / 2U;
    if (slots > kUfsRegionSlots) slots = kUfsRegionSlots;

    IOLock *lock = IOLockAlloc();
    if (!lock) {
        *why = "slot lock";
        return FALSE;
    }
    gHost.lock = lock;

    *why = "DMA allocation";
    /* Smaller regions keep the same layout for their first slots: 16, then 8, then 1. */
    const UINT32 sizes[3] = {kUfsDmaBytes, kUfsDmaBytesEightSlots, kUfsDmaBytesOneSlot};
    const UINT32 counts[3] = {kUfsRegionSlots, 8U, 1U};
    for (UINT32 attempt = 0; attempt < 3U && !gHost.virt; ++attempt) {
        if (counts[attempt] > slots && counts[attempt] > 1U) continue;
        UINT8 *virt = nullptr;
        UINT64 phys = 0;
        IOBufferMemoryDescriptor *dma =
            contiguous(sizes[attempt], 0, wide, FALSE, &virt, &phys);
        if (!dma) continue;
        gHost.dma = dma;
        gHost.virt = virt;
        gHost.phys = phys;
        gHost.dmaBytes = sizes[attempt];
    }
    if (!gHost.virt) {
        *why = "DMA address/contiguity";
        IOLockFree(lock);
        gHost.lock = nullptr;
        return FALSE;
    }
    const UINT32 regionSlots = gHost.dmaBytes == kUfsDmaBytes
                                   ? slots
                                   : (gHost.dmaBytes == kUfsDmaBytesEightSlots
                                          ? (slots < 8U ? slots : 8U)
                                          : 1U);
    slotGeometryRegionA(regionSlots);
    slotPoolInit(regionSlots, lock);

    *why = "SMMU and request list";
    if (!stopLegacyQueue(why)) {
        failBringUp();
        return FALSE;
    }
    if (!attachStorageStream(why)) {
        failBringUp();
        return FALSE;
    }
    attachExtraStreamIfRequested();

    gDmaLimit = computeDmaLimit(wide);
    LOG_INFO(TAG_UFS, UFS_CORE, "cap=%08x slots=%u region=%u dma=%llx+%u dmalimit=%llx\n", cap,
             gSlotCount, regionSlots, static_cast<unsigned long long>(gHost.phys), gHost.dmaBytes,
             static_cast<unsigned long long>(gDmaLimit));

    UINT32 wcList = 1, zeroCopy = 1;
    if (PE_parse_boot_argn("native-ufs-zero-copy", &zeroCopy, sizeof(zeroCopy))) {
        gZeroCopy = zeroCopy != 0U;
    }
    PE_parse_boot_argn("native-ufs-wc-list", &wcList, sizeof(wcList));
    if (wcList != 0U) slotsUpgrade(regionSlots, entries, wide);

    if (!startQueue(why)) {
        failBringUp();
        return FALSE;
    }
    if (hostNop() != kUfsStatusOk) {
        gHost.ready = FALSE;
        *why = "NOP OUT";
        failBringUp();
        return FALSE;
    }
    if (!deviceReady(why)) {
        gHost.ready = FALSE;
        failBringUp();
        return FALSE;
    }
    gHost.ready = TRUE;
    LOG_INFO(TAG_UFS, UFS_CORE, "transport up: %u slots, zero-copy=%u, irq=%u\n", gSlotCount,
             gZeroCopy ? 1U : 0U, gIrqMode ? 1U : 0U);
    return TRUE;
}

BOOL controllerReady(VOID)
{
    return gHost.ready;
}

BOOL controllerPoisoned(VOID)
{
    return gHost.poisoned;
}

BOOL controllerPanicMode(VOID)
{
    return __atomic_load_n(&gHost.panic, __ATOMIC_ACQUIRE);
}

VOID controllerEnterPanicMode(VOID)
{
    __atomic_store_n(&gPanicOwner, current_thread(), __ATOMIC_RELEASE);
    __atomic_store_n(&gHost.panic, TRUE, __ATOMIC_RELEASE);
}

UINT64 controllerDmaLimit(VOID)
{
    return gDmaLimit;
}

BOOL slotTake(CommandSlot *outSlot)
{
    if (!outSlot || !gHost.lock) return FALSE;
    if (usePanicSlotPath()) {
        /* Other CPUs may be halted while holding gHost.lock, or still running normal APFS I/O
         * if cross-call halt failed: take the reserved last slot without gHost.lock, serialized
         * atomically by gPanicSlotBusy so no two callers can ever collide on slot 31 and poison
         * the controller. Normal threads on other CPUs stay on slots 0..gSlotCount-2. */
        if (gSlotCount > 1U) {
            for (UINT32 tries = 0; tries < 5000000U; ++tries) {
                if (__atomic_exchange_n(&gPanicSlotBusy, 1U, __ATOMIC_ACQ_REL) == 0U) {
                    *outSlot = gSlotGeom[gSlotCount - 1U];
                    return TRUE;
                }
                IODelay(1);
            }
            return FALSE;
        }
        for (UINT32 tries = 0; tries < 200000U; ++tries) {
            if (IOLockTryLock(gHost.lock)) {
                const BOOL free = (gSlotFree & 1U) != 0U;
                if (free) gSlotFree &= ~1U;
                IOLockUnlock(gHost.lock);
                if (free) {
                    __atomic_store_n(&gPanicSlotBusy, 1U, __ATOMIC_RELEASE);
                    *outSlot = gSlotGeom[0];
                    return TRUE;
                }
            }
            IODelay(1);
        }
        return FALSE;
    }
    IOLockLock(gHost.lock);
    UINT32 index = 0;
    if (gSlotFree != 0U) {
        index = static_cast<UINT32>(__builtin_ctz(gSlotFree));
        gSlotFree &= ~(1U << index);
    } else {
        /* Arrival order, and a freed slot goes straight to the oldest waiter so no taker can be
         * passed over indefinitely. */
        ++gSlotWaits;
        SlotWaiter waiter = {nullptr, -1};
        if (gWaitTail) {
            gWaitTail->next = &waiter;
        } else {
            gWaitHead = &waiter;
        }
        gWaitTail = &waiter;
        __atomic_fetch_add(&gSlotWaitersNow, 1, __ATOMIC_RELAXED);
        while (waiter.slot < 0) IOLockSleep(gHost.lock, &waiter, THREAD_UNINT);
        __atomic_fetch_sub(&gSlotWaitersNow, 1, __ATOMIC_RELAXED);
        index = static_cast<UINT32>(waiter.slot);
    }
    ++gSlotsBusy;
    if (gSlotsBusy > gSlotsPeak) gSlotsPeak = gSlotsBusy;
    IOLockUnlock(gHost.lock);
    *outSlot = gSlotGeom[index];
    return TRUE;
}

VOID slotGive(const CommandSlot &slot)
{
    if (!gHost.lock) return;
    if (isPanicSlot(slot.index)) {
        __atomic_store_n(&gPanicSlotBusy, 0U, __ATOMIC_RELEASE);
        return;
    }
    if (gSlotCount == 1U && usePanicSlotPath()) {
        if (IOLockTryLock(gHost.lock)) {
            gSlotFree |= 1U;
            IOLockUnlock(gHost.lock);
        }
        __atomic_store_n(&gPanicSlotBusy, 0U, __ATOMIC_RELEASE);
        return;
    }
    IOLockLock(gHost.lock);
    if (gSlotsBusy > 0U) --gSlotsBusy;
    if (SlotWaiter *waiter = gWaitHead) {
        gWaitHead = waiter->next;
        if (!gWaitHead) gWaitTail = nullptr;
        waiter->slot = static_cast<int>(slot.index);
        IOLockWakeup(gHost.lock, waiter, true);
    } else {
        gSlotFree |= 1U << slot.index;
    }
    IOLockUnlock(gHost.lock);
}

VOID slotPoolStats(UINT32 *slots, UINT32 *peak, UINT64 *waits)
{
    if (slots) *slots = gSlotCount;
    if (peak) *peak = gSlotsPeak;
    if (waits) *waits = gSlotWaits;
}

UINT64 dmaAddress(const VOID *kernelVa)
{
    const UINT64 address = ml_vtophys(reinterpret_cast<vm_offset_t>(kernelVa));
    return address != 0U && address < gDmaLimit && gDmaLimit - address >= 4096U ? address : 0U;
}

unsigned buildPrds(const VOID *buffer, UINT64 bytes, PrdEntry *prd)
{
    if (!gZeroCopy || prd == nullptr || (reinterpret_cast<UINTPTR>(buffer) & 4095U) != 0U ||
        bytes == 0U || (bytes & 4095U) != 0U || bytes > kUfsXferMax) {
        return 0;
    }
    unsigned count = 0;
    for (UINT64 at = 0; at < bytes; at += 4096U) {
        const UINT64 address = dmaAddress(static_cast<const UINT8 *>(buffer) + at);
        if (address == 0U || (address & 4095U) != 0U) return 0;
        if (count != 0U && prd[count - 1U].addr + prd[count - 1U].bytes == address &&
            prd[count - 1U].bytes + 4096U <= kUfsPrdMax) {
            prd[count - 1U].bytes += 4096U;
        } else {
            if (count == kUfsMaxPrds) return 0;
            prd[count].addr = address;
            prd[count].bytes = 4096U;
            ++count;
        }
    }
    return count;
}

INT32 scsiCommand(const CommandSlot &slot, UINT8 lun, const UINT8 *cdb, UINT32 cdbLength,
                  UINT32 direction, UINT32 dataBytes, UINT32 timeoutUs, UINT32 *scsiStatus,
                  const PrdEntry *prd, unsigned prds, const VOID *buffer)
{
    if (scsiStatus) *scsiStatus = 0xFFFFU;
    if (!scsiStatus || !cdb || cdbLength == 0U || cdbLength > 16U ||
        dataBytes > (prds != 0U ? kUfsXferMax : kUfsDataMax) || direction > kUfsDirFromDevice ||
        (dataBytes & 3U) != 0U || (dataBytes == 0U) != (direction == kUfsDirNone)) {
        return kUfsStatusBadArgument;
    }
    if (!slotClearUcd(slot)) return kUfsStatusNotReady;
    gLast.lun = lun;
    gLast.opcode = cdb[0];
    UINT8 *ucd = slot.ucd;
    const UINT8 tag = static_cast<UINT8>(slot.entry);
    ucd[0] = kUpiuCommand;
    ucd[1] = direction == kUfsDirFromDevice ? kUpiuFlagDataIn
                                            : (direction == kUfsDirToDevice ? kUpiuFlagDataOut : 0U);
    ucd[2] = lun;
    ucd[3] = tag;
    putBe32(ucd + 12, dataBytes);
    for (UINT32 index = 0; index < cdbLength; ++index) ucd[16 + index] = cdb[index];
    UINT64 deadline = 0;
    UINT32 ocs = kUfsUtrdDword2OcsInvalid;
    INT32 status = issueCommand(slot, direction, dataBytes, timeoutUs, &deadline, &ocs,
                                prds != 0U ? prd : nullptr, prds, buffer);
    if (status != kUfsStatusOk) return status;
    status = awaitCommand(slot, dataBytes, deadline, &ocs,
                          prds != 0U ? buffer : nullptr, direction);
    if (status != kUfsStatusOk) return status;
    status = checkResponse(slot, kUpiuResponse, lun, tag);
    if (status != kUfsStatusOk) return status;
    const UINT8 *rsp = slot.ucd + kUfsRspOffset;
    *scsiStatus = (static_cast<UINT32>(rsp[6]) << 8) | rsp[7];
    gLast.scsi = *scsiStatus;
    gLast.residual = loadBe32(rsp + 12);
    const UINT32 length = (static_cast<UINT32>(rsp[10]) << 8) | rsp[11];
    if (length != 0U) {
        const UINT32 senseLength = (static_cast<UINT32>(rsp[32]) << 8) | rsp[33];
        if (length < 2U || senseLength > length - 2U) return protocolError(4, &slot);
        const UINT8 *sense = rsp + 34;
        if (senseLength >= 14U &&
            ((sense[0] & 0x7FU) == 0x70U || (sense[0] & 0x7FU) == 0x71U)) {
            gLast.sense = (static_cast<UINT32>(sense[2] & 0x0FU) << 16) |
                          (static_cast<UINT32>(sense[12]) << 8) | sense[13];
        } else if (senseLength >= 4U &&
                   ((sense[0] & 0x7FU) == 0x72U || (sense[0] & 0x7FU) == 0x73U)) {
            gLast.sense = (static_cast<UINT32>(sense[1] & 0x0FU) << 16) |
                          (static_cast<UINT32>(sense[2]) << 8) | sense[3];
        }
    }
    if (*scsiStatus == 0U && ((rsp[1] & 0x60U) != 0U || gLast.residual != 0U)) {
        return protocolError(6, &slot);
    }
    return recordTransport(*scsiStatus == 0U ? kUfsStatusOk : kUfsStatusNotReady, ocs);
}

INT32 scsiCommandAnySlot(UINT8 lun, const UINT8 *cdb, UINT32 cdbLength, UINT32 direction,
                         UINT32 dataBytes, UINT32 timeoutUs, UINT32 *scsiStatus,
                         const PrdEntry *prd, unsigned prds, const VOID *buffer)
{
    CommandSlot slot{};
    if (!slotTake(&slot)) return kUfsStatusNotReady;
    const INT32 status =
        scsiCommand(slot, lun, cdb, cdbLength, direction, dataBytes, timeoutUs, scsiStatus, prd,
                    prds, buffer);
    slotGive(slot);
    return status;
}

BOOL scsiRetryable(INT32 status, UINT32 scsiStatus, UINT32 attempt)
{
    if (status != kUfsStatusNotReady ||
        (scsiStatus != kScsiStatusBusy && scsiStatus != kScsiStatusTaskSetFull) ||
        attempt >= kUfsBusyRetries) {
        return FALSE;
    }
    __atomic_fetch_add(&gBusyRetries, 1, __ATOMIC_RELAXED);
    IODelay(attempt < 4U ? 50U << attempt : 1000U);
    return TRUE;
}

INT32 queryRead(UINT8 opcode, UINT8 idn, UINT32 *value)
{
    if (!value || (opcode != kUfsQueryReadDescriptor && opcode != kUfsQueryReadFlag)) {
        return kUfsStatusBadArgument;
    }
    const CommandSlot slot = gSlotGeom[0];
    if (!slotClearUcd(slot)) return kUfsStatusNotReady;
    UINT8 *ucd = slot.ucd;
    ucd[0] = kUpiuQueryRequest;
    ucd[3] = 1;
    ucd[5] = 0x01; /* standard read request (header dword 1, byte 1) */
    ucd[12] = opcode;
    ucd[13] = idn;
    UINT32 ocs = kUfsUtrdDword2OcsInvalid;
    INT32 status = issueAndAwait(slot, kUfsDirNone, 0, kUfsTimeoutQuery, &ocs, nullptr, 0, nullptr);
    if (status != kUfsStatusOk) return status;
    status = checkResponse(slot, kUpiuQueryResponse, 0, 1);
    if (status != kUfsStatusOk) return status;
    const UINT8 *rsp = ucd + kUfsRspOffset;
    if (rsp[10] != 0U || rsp[11] != 0U) return protocolError(4, &slot);
    if (rsp[12] != opcode || rsp[13] != idn || rsp[14] != 0U || rsp[15] != 0U) {
        return protocolError(5, &slot);
    }
    if (rsp[6] != 0U) return kUfsStatusError;
    *value = loadBe32(rsp + 20);
    return kUfsStatusOk;
}

INT32 dmeGet(UINT32 attribute, UINT32 selector, UINT32 *value)
{
    if (!value) return kUfsStatusBadArgument;
    if (!gHost.hc || !gHost.ready || gHost.panic) return kUfsStatusNotReady;
    /* One UIC command at a time under the slot pool lock; interrupts stay masked for UIC, so
     * the completion is polled. */
    IOLockLock(gHost.lock);
    INT32 status = kUfsStatusNotReady;
    *value = 0xFFFFFFFFU;
    if (mmioWaitFor(kUfsRegHcs, kUfsHcsUcrdy, kUfsHcsUcrdy, kUfsTimeoutUic)) {
        mmioWrite(kUfsRegIs, kUfsIsUccs); /* clear a stale UIC completion */
        mmioWrite(kUfsRegUcmdarg1, (attribute << 16) | (selector & 0xFFFFU));
        mmioWrite(kUfsRegUcmdarg2, 0);
        mmioWrite(kUfsRegUcmdarg3, 0);
        mmioWrite(kUfsRegUiccmd, kUfsUicDmeGet);
        if (mmioWaitFor(kUfsRegIs, kUfsIsUccs, kUfsIsUccs, kUfsTimeoutUic)) {
            const UINT32 code = mmioRead(kUfsRegUcmdarg2) & 0xFFU;
            if (code == 0U) {
                *value = mmioRead(kUfsRegUcmdarg3);
                status = kUfsStatusOk;
            } else {
                *value = 0xFFFF0000U | code;
                status = kUfsStatusError;
            }
            mmioWrite(kUfsRegIs, kUfsIsUccs);
        }
    }
    IOLockUnlock(gHost.lock);
    return status;
}

VOID formatTransportText(CHAR8 *out, UINTN size)
{
    if (!out || size == 0U) return;
    UINT64 oldest = 0;
    UINT32 oldSlot = 0;
    const UINT64 now = mach_absolute_time();
    for (UINT32 slot = 0; slot < kUfsSlots; ++slot) {
        const UINT64 at = __atomic_load_n(&gSlotIssuedAt[slot], __ATOMIC_RELAXED);
        if (at != 0U && at < now && now - at > oldest) {
            oldest = now - at;
            oldSlot = slot;
        }
    }
    snprintf(out, size,
             "slots=%u peak=%u waits=%llu busy=%llu/%llu retries=%llu cmds=%llu direct=%llu "
             "staged=%llu irq=%u/%llu sleeps=%llu wakes=%llu pauses=%llu/%lluus "
             "mode=%u list=%u poison=%u/%u/%02x dma=%llx limit=%llx old=%llu/%02x/%u",
             gSlotCount, gSlotsPeak, static_cast<unsigned long long>(gSlotWaits),
             static_cast<unsigned long long>(gSlotsBusy),
             static_cast<unsigned long long>(__atomic_load_n(&gSlotWaitersNow, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(countOther(gBusyRetries)),
             static_cast<unsigned long long>(countOther(gCommands)),
             static_cast<unsigned long long>(countOther(gDirectCommands)),
             static_cast<unsigned long long>(countOther(gStagedCommands)), gIrqMode ? 1U : 0U,
             static_cast<unsigned long long>(countVolatile32(gIrqCount)),
             static_cast<unsigned long long>(countOther(gIrqSleeps)),
             static_cast<unsigned long long>(countOther(gIrqWakes)),
             static_cast<unsigned long long>(countOther(gWaitPauses)),
             static_cast<unsigned long long>(microsOf(countOther(gWaitPauseTicks))), gWaitMode,
             gListMode, gHost.poisoned ? 1U : 0U,
             gHost.poisoned ? gFirstPoison.where : 0U,
             gHost.poisoned ? gFirstPoison.opcode : 0U,
             static_cast<unsigned long long>(gHost.phys),
             static_cast<unsigned long long>(gDmaLimit),
             static_cast<unsigned long long>(microsOf(oldest) / 1000U),
             oldest != 0U ? gSlotOpcode[oldSlot] : static_cast<UINT8>(0),
             oldest != 0U ? oldSlot : 0U);
}

} /* namespace hal */
} /* namespace dagu_ufsdisk */

/* Counters the engine's read/write paths bump, kept in this TU because they describe the
 * transport (zero-copy versus staged) rather than the block planner. */
namespace dagu_ufsdisk {
namespace hal {

VOID noteCommandPath(BOOL direct)
{
    if (direct) {
        __atomic_fetch_add(&gDirectCommands, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&gStagedCommands, 1, __ATOMIC_RELAXED);
    }
}

} /* namespace hal */
} /* namespace dagu_ufsdisk */

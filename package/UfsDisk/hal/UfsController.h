/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* package/UfsDisk/hal/UfsController.h
 *
 * [Layer B] SM8250 UFSHCI transport: MMIO, non-coherent DMA maintenance, the 32-slot
 * command pool, the completion interrupt plus hybrid polling, the UPIU/SCSI command
 * mechanics and the DME attribute read.
 *
 * This header carries **no IOKit type**: the whole HAL surface speaks the frozen
 * `dagu_ufsdisk::kUfsStatus*` codes from UfsEngineContract.h, so Layer B and Layer C can
 * be compiled and unit-tested on the macOS host without the kernel headers. Only
 * UfsController.cpp reaches into IOKit/XNU (IOMemoryDescriptor, IOBufferMemoryDescriptor,
 * IOLock, thread wait, mach time).
 *
 * Locking contract (see ARCHITECTURE.md "lock order"):
 *   Level 1 UfsStripeLock (engine)  ->  Level 2 UfsDmaPool (engine)  ->  Level 3 slot pool.
 *   slotTake() acquires the slot-pool lock only for the take/give itself, never across an
 *   I/O. In panic mode the pool lock is tried, never slept on.
 */
#ifndef DAGU_UFSDISK_HAL_CONTROLLER_H
#define DAGU_UFSDISK_HAL_CONTROLLER_H

#include "types.h"
#include "UfsDiskAbi.h"
#include "UfsEngineContract.h"
#include "UfsRegs.h"

namespace dagu_ufsdisk {
namespace hal {

/* One command slot: its request-list entry (UTRD), UTP command descriptor (UCD) and staged
 * data area, with the DMA addresses of the latter two. */
struct CommandSlot {
    UINT32 index;
    UINT32 entry; /* request-list entry, also the UPIU task tag */
    UINT32 bit;   /* doorbell bit of that entry */
    UINT8 *utrd;
    UINT8 *ucd;
    UINT8 *data;
    UINT64 ucdPhys;
    UINT64 dataPhys;
};

/* ---- MMIO --------------------------------------------------------------------------------- */
/* Ordered 32-bit register access into the mapped controller. mmioWrite() issues a `dsb sy`
 * before and after the store: on this platform the controller samples the doorbell and the
 * list base through a non-coherent path and reordering across the store is observable. */
UINT32 mmioRead(UINT32 offset);
VOID   mmioWrite(UINT32 offset, UINT32 value);
VOID   mmioBarrier(VOID);
/* Poll `offset` until `(value & mask) == (wanted & mask)`, at most `timeoutUs` microseconds.
 * Returns FALSE on timeout (and records it in the transport diagnostic). */
BOOL mmioWaitFor(UINT32 offset, UINT32 mask, UINT32 wanted, UINT32 timeoutUs);

/* ---- Non-coherent DMA cache maintenance (ARM64) -------------------------------------------- */
/* The UFS stream is not cache coherent with the CPU. Clean before the device reads, clean and
 * invalidate before the CPU rewrites a shared line, invalidate only after the device wrote
 * (a clean there would write back a stale copy over the fresh DMA result). All three operate
 * on whole 64-byte lines and bracket the loop with `dsb sy`. */
VOID cacheClean(const VOID *start, UINTN length);
VOID cacheCleanInvalidate(const VOID *start, UINTN length);
VOID cacheInvalidate(const VOID *start, UINTN length);

/* ---- Lifecycle ----------------------------------------------------------------------------- */
/* Take the controller over from ABL: map it, allocate the DMA region, replace ABL's request
 * list, route the UFS stream (SID 0x00E0) through the single-authority apps-SMMU bypass,
 * start the queue, prove the transport with NOP OUT, wake the device and wait for LUN 0.
 * Idempotent. On refusal returns FALSE and points *why at a static reason string; nothing is
 * ever written to storage here. */
BOOL controllerBringUp(const CHAR8 **why);
BOOL controllerReady(VOID);
BOOL controllerPoisoned(VOID);
BOOL controllerPanicMode(VOID);
/* Latch panic mode: from here on every command polls (no sleeping) and the last slot is
 * reserved for the panic writer. */
VOID controllerEnterPanicMode(VOID);
/* Widest physical address the storage stream can reach (0 until bring-up succeeded). */
UINT64 controllerDmaLimit(VOID);

/* ---- Command slot pool --------------------------------------------------------------------- */
/* Take a free slot (blocks when the pool is empty), or - in panic mode - the slot reserved for
 * the panic path without ever sleeping. */
BOOL slotTake(CommandSlot *outSlot);
VOID slotGive(const CommandSlot &slot);
VOID slotPoolStats(UINT32 *slots, UINT32 *peak, UINT64 *waits);

/* ---- Transfers ----------------------------------------------------------------------------- */
/* Physical address of a kernel VA if the storage stream can reach it, else 0 (no zero-copy). */
UINT64 dmaAddress(const VOID *kernelVa);
/* PRDT of a buffer for zero-copy: its pages' DMA addresses, adjacent pages merged. 0 when the
 * buffer does not qualify (not page aligned, not a whole number of pages, longer than
 * kUfsXferMax, an unreachable page, more than kUfsMaxPrds entries). */
unsigned buildPrds(const VOID *buffer, UINT64 bytes, PrdEntry *prd);

/* Run one SCSI command on `slot`. `direction` is kUfsDir*; `prd`/`prds` describe a zero-copy
 * buffer (`buffer`), otherwise the slot's staged data area is used. */
INT32 scsiCommand(const CommandSlot &slot, UINT8 lun, const UINT8 *cdb, UINT32 cdbLength,
                  UINT32 direction, UINT32 dataBytes, UINT32 timeoutUs, UINT32 *scsiStatus,
                  const PrdEntry *prd = nullptr, unsigned prds = 0, const VOID *buffer = nullptr);
/* Same, taking and returning a slot from the pool itself. */
INT32 scsiCommandAnySlot(UINT8 lun, const UINT8 *cdb, UINT32 cdbLength, UINT32 direction,
                         UINT32 dataBytes, UINT32 timeoutUs, UINT32 *scsiStatus,
                         const PrdEntry *prd = nullptr, unsigned prds = 0,
                         const VOID *buffer = nullptr);
/* TRUE when the device refused the command for now (BUSY or TASK SET FULL) and `attempt` is
 * still inside the retry schedule; sleeps the back-off and counts the retry. */
BOOL scsiRetryable(INT32 status, UINT32 scsiStatus, UINT32 attempt);

/* Query Request (READ ATTRIBUTE / READ FLAG) on the well-known device LU. */
INT32 queryRead(UINT8 opcode, UINT8 idn, UINT32 *value);
/* DME_GET through the UIC command registers (read-only UniPro attribute). */
INT32 dmeGet(UINT32 attribute, UINT32 selector, UINT32 *value);

/* One-line transport telemetry (slots, retries, interrupts, poison state, DMA limit). */
VOID formatTransportText(CHAR8 *out, UINTN size);

/* Bump the zero-copy / staged command counters. Called by the block layer once per command so
 * the transport telemetry can tell how many transfers went straight to the caller's pages. */
VOID noteCommandPath(BOOL direct);

} /* namespace hal */
} /* namespace dagu_ufsdisk */

#endif /* DAGU_UFSDISK_HAL_CONTROLLER_H */

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu (Xiaomi Pad 6, SM8250-AC) S3-0: the SLPI/SSC transport -- firmware, PAS, SMEM, GLINK.
 *
 * DaguSlpiProbe.h is the contract, DaguSlpiCore.h the frozen facts and DaguSlpiInternal.h the
 * split's internal surface. This file is the hardware half: it is the only SLPI translation
 * unit that maps a register window, rings a doorbell, reads the UFS FAT volume or owns the one
 * QcomGlink. It deliberately follows DaguAdspLoad.cpp step for step, because that sequence is
 * the one this board's own bring-up already proved: the same windows, the same TCSR-mutex SMEM
 * allocation, the same AOSS QMP load_state mailbox, the same `qcomPasLoad()` with
 * `kQcomPasAdspPolicy`, the same "unmap the carveout before AUTH" rule that QcomPas enforces
 * from the inside, and the same GLINK binding of items 478/479/480. Only three things differ,
 * and all three are the DT's numbers, not this file's opinion:
 *
 *   PAS id 12 with 0x88c00000 + 0x02f00000 (47 MiB), firmware "slpi";
 *   SMEM host 3 for the APPS <-> SSC partition (so 478/479/480 and 481 live in *that* partition
 *   and 430 is the one item we allocate there), crash reason 424 in the global partition;
 *   IPCC client 4 with GLINK on signal 0 and SMP2P on signal 2 -- but *send only*: the receive
 *   half of 0x00408000 belongs to DaguAdspLoad.cpp, which already attached the line and drains
 *   RECV_ID in its handler. This file never reads RECV_ID, never writes RECV_CLEAR and never
 *   enables a receive interrupt of its own (doing that on a line the ADSP handler already owns
 *   is how an unhandled-interrupt storm starts); it rings the SSC's doorbell and then polls
 *   shared memory, which is the "poll memory, never a device register" discipline.
 *
 * The six instruments one round records live in the record this file fills; the round's staging
 * (and the dryrun) is DaguSlpiBoot.cpp's, the SEE client DaguSlpiSee.cpp's.
 *
 * Wave 2 migration: the register windows are package/core/Common/mmio's DaguMmioWindow /
 * daguMmioMapOnce / daguMmioUnmap (with the cache mode named at the call site instead of an
 * IOOptionBits literal), the clock is package/core/Common/time's daguMs(), the firmware reader
 * is package/core/Common/fs's DaguFirmware.h (DaguUfsFatCtx + daguFirmwareUfsMountAndFind +
 * daguFirmwareFormatSegmentPath + daguFirmwareCopyFileChunked), the SMEM mutex and crash text
 * are QcomSmem's qcom_smem_hw_lock/qcom_smem_hw_unlock/qcom_smem_crash_reason, the SMP2P
 * inbound read is QcomSmp2p's qcom_smp2p_read_smem_entry, the AOSS mailbox is QcomQmp's
 * qcom_qmp_send_blocking (skip_if_open, so the ADSP's live channel is adopted, never re-opened)
 * and the doorbell is QcomScm.h's qcom_ipcc_ring. No private copy of any of them is left here.
 *
 * The QMP mailbox is shared with the ADSP too. DaguAdspLoad opened 0x0C300000 at boot, so a
 * second handshake would reset a live channel; this file therefore adopts a live channel
 * (qcom_qmp_send_blocking(..., skip_if_open = TRUE)) and records `qmpShared` when it did.
 *
 * Zero static constructors: every file-scope object is a zero-initialised POD (the DaguMmioWindow
 * handles, the SMEM/GLINK/SMP2P views, the FAT volume, the MDT image, the bounce buffers, the
 * intent storage), so this object has no __GLOBAL__sub_I_* and adds nothing to
 * __DATA,__mod_init_func. No allocation beyond the two IOKit descriptors the PAS call itself
 * owns, no floating point (the module compiles with -mgeneral-regs-only), and no waits outside
 * the bounded polls the header documents. */
#include "types.h"
#include "DaguSlpiInternal.h"
#include "DaguSlpiProbe.h"

#if defined(DAGU_SLPI_KERNEL)

#include "scm/QcomScm.h"     /* SMC ids and qcom_ipcc_ring() */
#include "scm/QcomMdt.h"     /* the MDT/PIL image parser */
#include "scm/QcomPas.h"     /* the parameterised PAS loader + kQcomPasAdspPolicy */
#include "ipc/QcomSmem.h"    /* SMEM TOC/partition/item reader + the TCSR mutex */
#include "ipc/QcomSmp2p.h"   /* the SMP2P item layout + qcom_smp2p_read_smem_entry() */
#include "ipc/QcomGlink.h"   /* the GLINK transport */
#include "ipc/QcomFastRpc.h" /* QCOM_FASTRPC_GLINK_CHANNEL: the second channel's name */
#include "ipc/QcomQmp.h"     /* the AOSS mailbox + qcom_qmp_send_blocking() */
#include "ipc/QcomQrtr.h"    /* the QRTR v1 codec the receive callback decodes with */
#include "ipc/QcomSee.h"     /* QCOM_SEE_QMI_HDR_BYTES: the DATA-body length gate */
#include "fs/DaguFatFs.h"    /* the FAT32/FAT16 reader */
#include "fs/DaguFirmware.h" /* DaguUfsFatCtx + the split-image helpers */
#include "mmio/DaguMmio.h"   /* DaguMmioWindow: the one register mapping */
#include "time/DaguTime.h"   /* daguMs() */
#include "debug/DebugUtil.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <string.h>

namespace dagu_slpi_internal {

/* ---------------------------------------------------------------------------------------------
 * Windows and register helpers
 *
 * SMEM, IPCC and TCSR stay mapped for the life of the kernel (the console's own GLINK poll
 * reuses them); the QMP window is mapped best effort once, and the carveout window is released
 * by the PAS loader as soon as its step is over -- which is the one rule the load depends on.
 * ------------------------------------------------------------------------------------------- */
DaguMmioWindow gSmemWindow = DAGU_MMIO_WINDOW_INIT;
DaguMmioWindow gIpccWindow = DAGU_MMIO_WINDOW_INIT;
DaguMmioWindow gTcsrWindow = DAGU_MMIO_WINDOW_INIT;
DaguMmioWindow gQmpWindow = DAGU_MMIO_WINDOW_INIT;
DaguMmioWindow gCarveoutWindow = DAGU_MMIO_WINDOW_INIT;

QcomSmem gSmem = {};
QcomSmemPartition gPart = {};
QcomSmp2p gSmp2p = {};

/* Step 1 of the round. daguMmioMapOnce() is idempotent, so a second round re-uses the mapping
 * the boot round made instead of leaking a page of kernel VA per attempt; the cache mode is
 * named per window because this is the one place the choice is made. */
INT32 mapWindows(BOOL dryRun)
{
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 1: map windows (smem/tcsr%s)\n",
             dryRun ? "" : "/ipcc/qmp");
    if (daguMmioMapOnce(&gSmemWindow, DAGU_SLPI_SMEM_PHYS, (UINT32)DAGU_SLPI_SMEM_SIZE,
                        DAGU_MMIO_CACHE_INHIBIT) == FALSE) {
        return -12;
    }
    gSmem.base = gSmemWindow.va;
    gSmem.size = (UINT32)DAGU_SLPI_SMEM_SIZE;

    if (daguMmioMapOnce(&gTcsrWindow, DAGU_SLPI_TCSR_MUTEX_BASE, DAGU_SLPI_TCSR_WINDOW_BYTES,
                        DAGU_MMIO_CACHE_INHIBIT) == FALSE) {
        return -12;
    }
    if (!dryRun) {
        if (daguMmioMapOnce(&gIpccWindow, DAGU_SLPI_IPCC_PHYS, DAGU_SLPI_IPCC_SIZE,
                            DAGU_MMIO_CACHE_INHIBIT) == FALSE) {
            return -12;
        }
        /* Best effort: the QMP step reports a missing window itself (-12), and a board whose
         * AOP mailbox is not there still boots its sensor DSP. */
        (VOID)daguMmioMapOnce(&gQmpWindow, DAGU_SLPI_QMP_PHYS, DAGU_SLPI_QMP_SIZE,
                              DAGU_MMIO_CACHE_INHIBIT);
    }
    return 0;
}

/* The UFS partition reader the boot already has (package/drivers/UfsDisk, forced into the
 * kernel image). DaguFirmware.h declares both weak_import, so a kernel built without it still
 * links and the probe reports DaguSlpiNoUfs instead of pretending. */
BOOL ufsSymbolsAvailable(VOID)
{
    return (native_ufs_part_find != nullptr) && (native_ufs_part_read != nullptr);
}

/* ---------------------------------------------------------------------------------------------
 * SMEM: the APPS <-> SSC partition (host 0 <-> host 3) under the TCSR hardware mutex.
 * ------------------------------------------------------------------------------------------- */
INT32 smemItem(UINT16 item, UINT32 *offset, UINT32 *size)
{
    return qcom_smem_find(&gSmem, &gPart, item, offset, size);
}

/* Allocates (or adopts) one SMEM item of the host-3 partition. QcomSmemExists is success for
 * this driver: the bootloader or a previous round may have made it, and both are the same
 * item with the same contract. */
INT32 smemEnsure(UINT16 item, UINT32 bytes)
{
    UINT32 waits = 0u;
    INT32 rc;

    if (qcom_smem_hw_lock(gTcsrWindow.va, (UINT32)DAGU_SLPI_TCSR_MUTEX_STRIDE,
                          DAGU_SLPI_TCSR_MUTEX_INDEX, QCOM_TCSR_MUTEX_TRIES,
                          QCOM_TCSR_MUTEX_DELAY_US, IODelay, &waits) == FALSE) {
        return -16;
    }
    rc = qcom_smem_alloc(&gSmem, &gPart, item, bytes);
    qcom_smem_hw_unlock(gTcsrWindow.va, (UINT32)DAGU_SLPI_TCSR_MUTEX_STRIDE,
                        DAGU_SLPI_TCSR_MUTEX_INDEX);
    if (rc == QcomSmemExists) return QcomSmemOk;
    return rc;
}

/* ---------------------------------------------------------------------------------------------
 * IPCC doorbells: client 4 (SSC), GLINK on signal 0 and SMP2P on signal 2.
 * ------------------------------------------------------------------------------------------- */
/* Send only. 0x00408000 is shared with the ADSP: DaguAdspLoad.cpp already attached
 * DAGU_IPCC_INTID and its handler clears RECV_ID, so a second reader here would steal its
 * doorbells, and enabling client 4's receive interrupt would hand the SSC column to an owner
 * that never clears it -- an interrupt storm on a line this file does not own. The SSC's answer
 * is polled out of shared memory instead (SMP2P item 481 and the GLINK RX FIFO), which is also
 * the only kind of polling a shared mailbox tolerates. */
VOID ipccRing(UINT32 client, UINT32 signal)
{
    qcom_ipcc_ring(gIpccWindow.va, client, signal);
}

/* ---------------------------------------------------------------------------------------------
 * Firmware: modem_a / modem / modem_b -> FAT32 -> image/slpi.mdt + image/slpi.bNN
 * ------------------------------------------------------------------------------------------- */
DaguFatVolume gVolume = {};
DaguFatFile gMdtFile = {};
DaguUfsFatCtx gUfsFat = {};
QcomMdtImage gMdt = {};
UINT8 gMdtBuffer[DAGU_SLPI_MDT_BYTES] = {};
UINT8 gChunk[DAGU_SLPI_CHUNK_BYTES] = {};

INT32 mdtRead(void *context, UINT64 offset, void *to, BYTES length)
{
    (VOID)context;
    if (!to || offset > (UINT64)DAGU_SLPI_MDT_BYTES) return QcomMdtReadError;
    if ((UINT64)length > (UINT64)DAGU_SLPI_MDT_BYTES - offset) return QcomMdtReadError;
    memcpy(to, gMdtBuffer + (UINTN)offset, length);
    return 0;
}

/* "image/slpi.bXY": the two digits are the DECIMAL program-header index, which is the name the
 * split-image convention writes (mdt_loader.c's "b%02d"), not a hex nibble pair. The formatting
 * rule (and its refusal to truncate) is DaguFirmware.h's; this file only names the stem. */
BOOL segmentPath(UINT32 index, CHAR8 *path, UINT32 cap)
{
    static const CHAR8 kStem[] = "image/slpi";

    return daguFirmwareFormatSegmentPath(kStem, index, path, cap) ? TRUE : FALSE;
}

/* Mounts the first candidate partition that carries image/slpi.mdt, then parses its ELF program
 * headers; the loadable set must fit the 47 MiB carveout the DT reserves for PAS 12. */
INT32 loadFirmwareHeaders(DaguSlpiProbeState *out)
{
    static const CHAR8 *const kPartitions[] = {"modem_a", "modem", "modem_b"};
    const CHAR8 *chosen = nullptr;
    UINT32 index;

    if (daguFirmwareUfsMountAndFind(&gVolume, &gUfsFat, kPartitions,
                                    (UINT32)ARRAY_SIZE(kPartitions), DAGU_SLPI_MDT_PATH,
                                    &gMdtFile, &chosen) == FALSE ||
        chosen == nullptr) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "no FAT32 %s on modem_a/modem/modem_b\n",
                 DAGU_SLPI_MDT_PATH);
        return DaguSlpiNoFirmware;
    }
    out->fatMounted = true;
    for (index = 0; chosen[index] != 0 && index + 1u < DAGU_SLPI_PART_NAME; ++index) {
        out->firmwarePart[index] = chosen[index];
    }

    out->mdtFound = true;
    out->mdtBytes = gMdtFile.size;
    if (gMdtFile.size == 0u || gMdtFile.size > DAGU_SLPI_MDT_BYTES) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "slpi.mdt is %u bytes; buffer is %u\n",
                 (unsigned)gMdtFile.size, (unsigned)DAGU_SLPI_MDT_BYTES);
        return QcomMdtTooSmall;
    }
    if (dagu_fat_read_file(&gVolume, &gMdtFile, 0u, gMdtBuffer, gMdtFile.size) != DaguFatOk) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "slpi.mdt read failed (%u bytes)\n",
                 (unsigned)gMdtFile.size);
        return DaguFatIoError;
    }

    out->mdtRc = qcom_mdt_parse(&gMdt, gMdtFile.size, mdtRead, nullptr);
    if (out->mdtRc != QcomMdtOk) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "slpi.mdt parse rc=%d\n", (int)out->mdtRc);
        return out->mdtRc;
    }
    out->mdtPieces = qcom_mdt_piece_count(&gMdt);
    out->mdtRelocSpan = gMdt.reloc_span;
    out->carveoutOk = qcom_mdt_check_carveout(&gMdt, DAGU_SLPI_CARVEOUT_PHYS,
                                              DAGU_SLPI_CARVEOUT_SIZE) == QcomMdtOk;
    if (!out->carveoutOk) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI,
                  "slpi image does not fit the carveout: min=0x%llx span=0x%llx size=0x%llx\n",
                  (unsigned long long)gMdt.min_paddr, (unsigned long long)gMdt.reloc_span,
                  (unsigned long long)DAGU_SLPI_CARVEOUT_SIZE);
        return QcomMdtNoSpace;
    }
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI,
              "slpi.mdt %u B part=%s pieces=%u min=0x%llx span=0x%llx\n",
              (unsigned)out->mdtBytes, out->firmwarePart, (unsigned)out->mdtPieces,
              (unsigned long long)gMdt.min_paddr, (unsigned long long)out->mdtRelocSpan);
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * SMP2P: item 481 "slave-kernel" (READY / FATAL / UNVOTE / STOP_ACK) and item 424 crash text.
 * ------------------------------------------------------------------------------------------- */
INT32 smp2pSlaveBits(DaguSlpiProbeState *out, UINT32 *bits)
{
    UINT32 offset = 0u;
    UINT32 size = 0u;
    UINT32 value = 0u;

    /* QcomSmp2p.h locates the item, validates the magic/version/pids and reads the named entry;
     * this wrapper only records where the item was found. */
    if (qcom_smp2p_read_smem_entry(&gSmem, &gPart, (UINT16)DAGU_SLPI_SMP2P_ITEM_IN,
                                   (UINT16)DAGU_SLPI_SMEM_HOST_APPS,
                                   (UINT16)DAGU_SLPI_SMEM_HOST_REMOTE, DAGU_SLPI_SMP2P_ENTRY_IN,
                                   &value, &offset, &size) != 1) {
        return 0;
    }
    out->smp2pInOffset = offset;
    out->smp2pInSize = size;
    *bits = value;
    return 1;
}

/* Item 424 (SLPI crash reason, global partition): sanitised printable ASCII, NUL terminated. */
BOOL readCrashReason(DaguSlpiProbeState *out)
{
    UINT32 raw = 0u;
    const BOOL got = qcom_smem_crash_reason(&gSmem, (UINT16)DAGU_SLPI_ITEM_CRASH, out->crashReason,
                                            DAGU_SLPI_CRASH_TEXT, &raw);

    out->crashPresent = (raw != 0u) ? true : false;
    out->crashSize = raw;
    return got;
}

/* ---------------------------------------------------------------------------------------------
 * AOSS QMP: the load_state mailbox, best effort (the reference board treats a refusal as
 * non-fatal, and so does this probe: the PAS call is what actually starts the remote).
 * ------------------------------------------------------------------------------------------- */
VOID qmpKick(VOID *context)
{
    (VOID)context;
    /* The AOSS QMP doorbell is the AOP's: IPCC client 0 with the GLINK_QMP signal. Ringing
     * client 4 here was the wrong mailbox -- it woke the SSC column (shared with the ADSP's
     * line) for a message the AOP was supposed to receive. */
    ipccRing(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP);
}

VOID qmpSleep(VOID *context, UINT32 ms)
{
    (VOID)context;
    IOSleep(ms);
}

UINT32 qmpNow(VOID *context)
{
    (VOID)context;
    return daguMs();
}

INT32 qmpLoadState(DaguSlpiProbeState *out)
{
    QcomQmpSendOpts opts = {};
    BOOL wasOpen = 0;
    UINT32 magic = 0u;
    INT32 rc;

    if (gQmpWindow.va == nullptr) return -12;

    /* 0x0C300000 is the *shared* AOSS mailbox: DaguAdspLoad opened the link at boot, and a
     * second handshake would rewrite the descriptor of a channel the ADSP is using. The blocking
     * helper probes the descriptor read-only first and, with skip_if_open, adopts a live channel
     * instead of re-initialising it -- which is the one safe way to ask "is somebody home". */
    opts.kick = qmpKick;
    opts.poll = nullptr;
    opts.now_ms = qmpNow;
    opts.sleep_ms = qmpSleep;
    opts.context = nullptr;
    opts.open_timeout_ms = DAGU_SLPI_QMP_OPEN_MS;
    opts.send_timeout_ms = DAGU_SLPI_QMP_SEND_MS;
    opts.skip_if_open = TRUE;

    rc = qcom_qmp_send_blocking(gQmpWindow.va != nullptr
                                    ? reinterpret_cast<volatile UINT32 *>(gQmpWindow.va)
                                    : nullptr,
                                DAGU_SLPI_QMP_SIZE, dagu_slpi_qmp_load_state(), &opts, &wasOpen,
                                &magic);
    if (wasOpen != 0) {
        out->qmpShared = TRUE;
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                 "AOSS QMP already open (shared with ADSP), skipping re-init\n");
        return 0;
    }
    if (rc == QCOM_QMP_TIMEOUT) return DaguSlpiTimeout;
    return rc;
}

/* ---------------------------------------------------------------------------------------------
 * The four PAS steps: one qcomPasLoad() with kQcomPasAdspPolicy.
 *
 * This file supplies only what needs IOKit and this board's storage: a < 4 GiB DMA metadata
 * buffer, one write-combined mapping of the carveout (released by the loader before AUTH), the
 * per-piece copy out of image/slpi.bNN, and the two PoC cleans. The metadata descriptor is
 * retained past AUTH by the policy, so releasing it is this file's job.
 * ------------------------------------------------------------------------------------------- */
IOBufferMemoryDescriptor *gMetadata = nullptr;

VOID releaseMetadata(VOID)
{
    if (!gMetadata) return;
    gMetadata->complete();
    gMetadata->release();
    gMetadata = nullptr;
}

VOID *pasMapCarveout(VOID *context, UINT64 pa, UINT64 size)
{
    (VOID)context;
    /* A temporary window: drop whatever an earlier piece left mapped before asking for this
     * one (daguMmioMapOnce() refuses a second range on a READY window on purpose -- silently
     * remapping would free the VA its users are reading). */
    daguMmioUnmap(&gCarveoutWindow);
    if (daguMmioMapOnce(&gCarveoutWindow, pa, (UINT32)size, DAGU_MMIO_CACHE_WC) == FALSE) {
        return nullptr;
    }
    return const_cast<UINT8 *>(gCarveoutWindow.va);
}

VOID pasUnmapCarveout(VOID *context, VOID *va)
{
    (VOID)context;
    (VOID)va;
    daguMmioUnmap(&gCarveoutWindow);
}

INT32 pasAllocMeta(VOID *context, UINT64 bytes, UINT64 *paOut, VOID **vaOut)
{
    IOBufferMemoryDescriptor *descriptor;
    UINT8 *va;
    UINT64 pa;

    (VOID)context;
    descriptor = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        /* 0xFFFFF000ULL, not 0xFFFFFFF000ULL: the FastRPC/DSP side addresses this buffer with a
         * 32-bit device address, and the dagu DMA rule is a strict < 4 GiB window. A 40-bit mask
         * would let the allocator hand back an address above 4 GiB that the DSP can never
         * translate or reach through the bypass SID. */
        (IOByteCount)bytes, 0xFFFFF000ULL);
    if (!descriptor || descriptor->prepare() != kIOReturnSuccess) {
        if (descriptor) descriptor->release();
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "metadata buffer %llu B alloc failed\n",
                  (unsigned long long)bytes);
        return -1;
    }
    va = static_cast<UINT8 *>(descriptor->getBytesNoCopy());
    pa = (UINT64)descriptor->getPhysicalSegment(0, nullptr);
    if (!va || !pa) {
        descriptor->complete();
        descriptor->release();
        return -1;
    }
    gMetadata = descriptor;
    if (paOut) *paOut = pa;
    if (vaOut) *vaOut = va;
    return 0;
}

VOID pasFreeMeta(VOID *context, VOID *va, UINT64 pa, UINT64 bytes)
{
    (VOID)context;
    (VOID)va;
    (VOID)pa;
    (VOID)bytes;
    releaseMetadata();
}

VOID pasCleanDcache(VOID *context, const VOID *va, UINT64 pa, UINT64 bytes)
{
    (VOID)context;
    (VOID)pa;
    if (va) {
        daguMmioCleanToPoc(va, (UINTN)bytes);
    } else {
        /* dc civac needs a virtual address; never hand it a physical one. */
        daguMmioBarrierFull();
    }
}

VOID pasBarrier(VOID *context)
{
    (VOID)context;
    daguMmioBarrierFull();
}

/* One PT_LOAD piece, read through gChunk so no piece size can overflow the stack. */
INT32 pasCopySegment(VOID *context, UINT32 index, UINT64 offset, UINT8 *dst, UINT64 len)
{
    DaguSlpiProbeState *out = static_cast<DaguSlpiProbeState *>(context);
    QcomMdtPiece piece = {};
    CHAR8 path[DAGU_SLPI_SEGMENT_PATH_BYTES + 4u] = {};
    DaguFatFile segment = {};

    if (!dst) return -1;
    if (qcom_mdt_piece_layout(&gMdt, index, &piece) != QcomMdtOk) return -1;
    if (piece.file_size == 0u || offset > piece.file_size || len > piece.file_size - offset) {
        return -1;
    }
    if (!segmentPath(index, path, (UINT32)sizeof(path))) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "segment %u: no b%02u file name\n", (unsigned)index,
                  (unsigned)index);
        return -1;
    }
    if (dagu_fat_find_path(&gVolume, path, &segment) != DaguFatOk) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "segment %u: %s missing\n", (unsigned)index, path);
        return -1;
    }
    if (segment.size < piece.file_size) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "%s is %u B, the header says %u\n", path,
                  (unsigned)segment.size, (unsigned)piece.file_size);
        return -1;
    }
    /* The chunked copy (bounce buffer, < 4 KiB at a time) is DaguFirmware.h's: the same loop
     * every other split-image loader in this tree runs. */
    if (daguFirmwareCopyFileChunked(&gVolume, &segment, offset, dst, len, gChunk,
                                    DAGU_SLPI_CHUNK_BYTES) != DAGU_FW_OK) {
        return -1;
    }
    if (out) out->segmentBytes += len;
    return 0;
}

/* Which stage a QcomPas refusal belongs to, so `stage` keeps saying both where the round got
 * to and where it stopped. */
INT32 pasStageFor(INT32 status)
{
    switch (status) {
    case QcomPasScmMemSetup:
        return DaguSlpiStageLoaded;
    case QcomPasScmAuthAndReset:
        return DaguSlpiStageStarted;
    default:
        return DaguSlpiStageFirmware;
    }
}

INT32 loadImage(DaguSlpiProbeState *out)
{
    QcomPasMemOps ops = {};
    QcomPasSource source = {};
    QcomPasRequest request = {};
    QcomPasResult result = {};
    const UINT64 metaBlob = qcom_mdt_metadata_size(&gMdt);
    INT32 rc;

    out->metaBytes = metaBlob;
    if (metaBlob == 0u || metaBlob > DAGU_SLPI_META_MAX) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "metadata blob %llu B (max %u)\n",
                  (unsigned long long)metaBlob, (unsigned)DAGU_SLPI_META_MAX);
        return QcomPasMetaTooLarge;
    }

    ops.mapCarveout = pasMapCarveout;
    ops.unmapCarveout = pasUnmapCarveout;
    ops.allocMeta = pasAllocMeta;
    ops.freeMeta = pasFreeMeta;
    ops.cleanDcache = pasCleanDcache;
    ops.barrier = pasBarrier;

    source.read = mdtRead;
    source.readContext = nullptr;
    source.copySegment = pasCopySegment;
    source.segmentContext = out;

    request.image = &gMdt;
    request.source = &source;
    request.policy = &kQcomPasAdspPolicy;
    request.pasId = DAGU_SLPI_PAS_ID;
    request.carveoutPa = DAGU_SLPI_CARVEOUT_PHYS;
    request.carveoutSize = DAGU_SLPI_CARVEOUT_SIZE;

    rc = qcomPasLoad(&request, &ops, &result);
    releaseMetadata();

    out->metaPa = result.metaPa;
    out->pasInitRc = (result.scmRc[QCOM_PAS_SCM_INIT_IMAGE] == QCOM_PAS_STEP_UNUSED)
                         ? 0
                         : result.scmRc[QCOM_PAS_SCM_INIT_IMAGE];
    out->pasMemRc = (result.scmRc[QCOM_PAS_SCM_MEM_SETUP] == QCOM_PAS_STEP_UNUSED)
                        ? 0
                        : result.scmRc[QCOM_PAS_SCM_MEM_SETUP];
    out->pasAuthRc = (result.scmRc[QCOM_PAS_SCM_AUTH] == QCOM_PAS_STEP_UNUSED)
                         ? 0
                         : result.scmRc[QCOM_PAS_SCM_AUTH];
    out->pasMemSetupBytes = (result.scmRc[QCOM_PAS_SCM_MEM_SETUP] == QCOM_PAS_STEP_UNUSED)
                                ? 0u
                                : (UINT32)DAGU_SLPI_CARVEOUT_SIZE;
    out->segmentsLoaded = result.segments;
    out->carveoutUnmapped = (gCarveoutWindow.va == nullptr);

    if (rc != QcomPasOk) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "PAS load refused: %s (%d) span=0x%llx segments=%u\n",
                  qcomPasStatusName(rc), (int)rc, (unsigned long long)result.imageSpan,
                  (unsigned)result.segments);
        return rc;
    }
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI,
              "PAS 12: init meta 0x%llx+%llu seg=%u/%llu B mem=0x%llx+0x%llx auth=%d unmap=%u\n",
              (unsigned long long)out->metaPa, (unsigned long long)metaBlob,
              (unsigned)out->segmentsLoaded, (unsigned long long)out->segmentBytes,
              (unsigned long long)DAGU_SLPI_CARVEOUT_PHYS,
              (unsigned long long)DAGU_SLPI_CARVEOUT_SIZE, (int)out->pasAuthRc,
              out->carveoutUnmapped ? 1u : 0u);
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * GLINK: the "IPCRTR" channel on items 478/479/480 of the host-3 partition.
 * ------------------------------------------------------------------------------------------- */
QcomGlink gLink = {};
QcomGlinkChannel *gChannel = nullptr;
UINT8 gIntentStorage[DAGU_SLPI_GLINK_INTENT_TOTAL] = {};
/* fdt.dts:7144's qcom,intents list has a 0x2000 tier; a pool smaller than that refuses the
 * remote's RX_INTENT_REQ for anything above it (the "iref" counter in the status line). */
static_assert(DAGU_SLPI_GLINK_INTENT_BYTES >= 0x2000u,
              "the IPCRTR intent pool must cover the DT's 0x2000 tier");
static_assert(DAGU_SLPI_GLINK_INTENT_TOTAL >= 0x8000u,
              "the IPCRTR intent pool must hold at least 32 KiB");
volatile UINT32 gChannelUp = 0u;
volatile UINT32 gQrtrSeen = 0u;   /* a frame arrived (any type) */
volatile UINT32 gHelloSeen = 0u;  /* the remote said HELLO */
volatile UINT32 gServerSeen = 0u; /* the remote announced a NEW_SERVER */
volatile UINT32 gReplyWindow = 0u;/* frames that arrive now count as answers */

VOID glinkKick(VOID *context)
{
    (VOID)context;
    ipccRing(kDaguSlpiIpccClientSsc, DAGU_SLPI_IPCC_SIGNAL_GLINK);
}

VOID glinkState(VOID *context, QcomGlinkChannel *channel, UINT8 up)
{
    (VOID)context;
    (VOID)channel;
    gChannelUp = up ? 1u : 0u;
}

BOOL channelUp(VOID)
{
    return (__atomic_load_n(&gChannelUp, __ATOMIC_ACQUIRE) != 0u) ? TRUE : FALSE;
}

VOID glinkStats(QcomGlinkStats *out)
{
    if (out == nullptr) return;
    qcom_glink_stats(&gLink, gChannel, out);
}

/* ---- S3-FastRPC Wave 1B: the shared-link gate ---------------------------------------------
 *
 * One QcomGlink, two channels ("IPCRTR" for QRTR/SEE and "fastrpcglink-apps-dsp" for FastRPC), so
 * every open / poll / send on the link runs under this gate. It is a home-grown atomic spin lock
 * rather than an IOLock/IOSimpleLock for two reasons:
 *
 *   - it must be reentrant for the same thread, because qcom_glink_poll() calls glinkReceive(),
 *     which may answer on the spot (seeSendResumeTxOnce's one qcom_glink_send), and a
 *     non-recursive lock would deadlock against itself inside the receive callback;
 *   - it must never allocate or sleep to acquire: the FastRPC engine and a `sensor.slpi see`
 *     round both take it from kernel threads, and IOLockAlloc()/lck_mutex_alloc() would need a
 *     lazy allocation race this file does not want.
 *
 * The discipline that makes a spin lock safe here: no IOSleep, and nothing that can sleep, while
 * the gate is held. glinkSend() therefore takes it per attempt and drops it before its 1 ms
 * retry sleep, and every critical section is one bounded FIFO drain long (qcom_glink_poll never
 * waits). A nested take from the owning thread only bumps the depth, so no self-deadlock.
 * ------------------------------------------------------------------------------------------- */
volatile UINT32 gLinkGate = 0u;
void *gLinkOwner = nullptr;
UINT32 gLinkDepth = 0u;
/* Set by glinkOpen() once qcom_glink_init() has bound the SMEM FIFOs, so the FastRPC side can
 * tell "the link exists" from "the SLPI is merely booted". */
volatile UINT32 gLinkReady = 0u;
QcomGlinkChannel *gFastRpcChannel = nullptr;

BOOL linkTake(VOID)
{
    void *self = (void *)current_thread();
    UINT32 spin;

    if (__atomic_load_n(&gLinkOwner, __ATOMIC_ACQUIRE) == self) {
        gLinkDepth++;
        return FALSE;
    }
    for (spin = 0u;; ++spin) {
        if (__atomic_exchange_n(&gLinkGate, 1u, __ATOMIC_ACQUIRE) == 0u) break;
        /* Bounded, sleep-free backoff: the holder is another kernel thread inside one
         * qcom_glink_poll() pass or one qcom_glink_send(). */
        __asm__ volatile("yield" ::: "memory");
        if ((spin & 0x3FFu) == 0x3FFu) IODelay(20u);
    }
    __atomic_store_n(&gLinkOwner, self, __ATOMIC_RELEASE);
    gLinkDepth = 1u;
    return TRUE;
}

VOID linkDrop(BOOL taken)
{
    if (gLinkDepth == 0u) return;
    gLinkDepth--;
    if (gLinkDepth != 0u) return;
    __atomic_store_n(&gLinkOwner, nullptr, __ATOMIC_RELEASE);
    if (taken) __atomic_store_n(&gLinkGate, 0u, __ATOMIC_RELEASE);
}

/* How many remote OPENs are parked waiting for a local qcom_glink_channel(). */
UINT32 parkedRemote(VOID)
{
    UINT32 i;
    UINT32 n = 0u;
    for (i = 0u; i < QCOM_GLINK_MAX_PENDING_REMOTE; ++i)
        if (gLink.pending_remote[i].valid) n++;
    return n;
}

/* Every GLINK message on the channel is exactly one QRTR frame. The callback runs inside
 * qcom_glink_poll(), whose buffer is only valid for this call, so everything is recorded here
 * and any answer is sent by the caller once poll() has returned. */
VOID glinkReceive(VOID *context, QcomGlinkChannel *channel, const UINT8 *data, UINT32 length)
{
    QcomQrtrHeader hdr = {};
    QcomQrtrControl ctrl = {};
    INT32 rc;

    DaguSlpiProbeState *st = activeState();

    (VOID)context;
    (VOID)channel;
    if (!data || length == 0u) return;
    st->qrtrBytes += length;
    rc = qcom_qrtr_decode_packet(data, length, &hdr, &ctrl);
    if (rc != QcomQrtrOk) {
        st->qrtrBadFrames++;
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "qrtr: %u B rejected rc=%d\n", (unsigned)length,
                  (int)rc);
        return;
    }
    gQrtrSeen = 1u;
    if (gReplyWindow != 0u) st->repliesSeen++;
    dagu_slpi_note_frame(st, hdr.type);

    /* ---- S3-1 Wave 2: QRTR flow control ----
     * A confirmed DATA frame is one of the sender's in-flight messages, and only a RESUME_TX
     * credits it back. The first device round lost exactly ten frames (6 then 4) to this:
     * QRTR_FLOW_CONTROL_LIMIT is 10, and with no credit the window never reopened. The credit
     * leaves from here rather than from pump() because it has to be on the wire before the
     * peer's next frame would be refused. */
    if (hdr.type == QCOM_QRTR_TYPE_DATA && hdr.confirmRx != 0u) {
        seeResumeTx(hdr.srcNode, hdr.dstNode, hdr.dstPort);
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "qrtr: RESUME_TX -> node %u for %u:%u\n",
                  (unsigned)hdr.srcNode, (unsigned)hdr.dstNode, (unsigned)hdr.dstPort);
    }

    /* S3-1 Wave 2: a DATA frame carries one QMI message for the SEE client. The header decoder
     * already refused a `size` that runs past `length`; the second half of that rule -- a QMI
     * message is at least its 7-byte header -- is checked here so a 3-byte DATA body is
     * reported by the QMI decoder instead of being read by it. */
    if (hdr.type == QCOM_QRTR_TYPE_DATA && length >= (QCOM_QRTR_HDR_BYTES + hdr.size) &&
        hdr.size >= QCOM_SEE_QMI_HDR_BYTES) {
        seeHandleQmi(hdr.dstPort, data + QCOM_QRTR_HDR_BYTES, hdr.size);
    }

    if (hdr.type == QCOM_QRTR_TYPE_HELLO) {
        gHelloSeen = 1u;
        if (st->helloNode == 0u) {
            st->helloNode = hdr.srcNode;
            st->helloPort = hdr.srcPort;
        }
        st->remoteNode = hdr.srcNode;
        st->remotePort = hdr.srcPort;
    } else if (qcom_qrtr_type_is_ctrl(hdr.type)) {
        if (hdr.srcNode != 0u) st->remoteNode = hdr.srcNode;
        if (hdr.srcPort != 0u) st->remotePort = hdr.srcPort;
        if (hdr.type == QCOM_QRTR_TYPE_NEW_SERVER) {
            gServerSeen = 1u;
            /* INFO, not DEBUG: the service directory is the answer S3-1 reads off the serial
             * console, one line per announced service. */
            LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
                     "qrtr NEW_SERVER svc=%u inst=0x%x node=%u port=%u\n",
                     (unsigned)ctrl.service, (unsigned)ctrl.instance, (unsigned)ctrl.node,
                     (unsigned)ctrl.port);
            (VOID)dagu_slpi_note_service(st, ctrl.service, ctrl.instance, ctrl.node, ctrl.port);
        }
    }
    LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "qrtr: %s %u B src=%u/%u size=%u\n",
              qcom_qrtr_type_name(hdr.type), (unsigned)length, (unsigned)hdr.srcNode,
              (unsigned)hdr.srcPort, (unsigned)hdr.size);
}

/* One poll round: bind the SSC's FIFO as soon as it exists (it makes 480 while its own GLINK
 * initialises), then move the state machine. Never waits, never reads a doorbell register: the
 * ring buffers in SMEM are the whole receive path. */
INT32 glinkService(VOID)
{
    UINT32 offset = 0u;
    UINT32 size = 0u;

    /* A RESUME_TX that found no free remote intent from inside the receive callback is owed to
     * the peer; this is the owner's thread trying again, never a nested poll. */
    seeFlushResumeTx();

    if (gLink.rx.data == nullptr &&
        smemItem((UINT16)DAGU_SLPI_GLINK_ITEM_RX, &offset, &size) == QcomSmemOk &&
        size >= DAGU_SLPI_GLINK_RX_MIN) {
        DaguSlpiProbeState *st = activeState();
        BOOL took = linkTake();
        st->smemGlinkRxOff = offset;
        st->smemGlinkRxSize = size;
        qcom_glink_set_rx(&gLink, gSmemWindow.va + offset, size);
        linkDrop(took);
    }
    {
        BOOL took = linkTake();
        const INT32 rc = qcom_glink_poll(&gLink);
        linkDrop(took);
        return rc;
    }
}

INT32 glinkSend(const UINT8 *frame, UINT32 bytes)
{
    UINT32 tries;

    if (!gChannel || gChannelUp == 0u) return QcomGlinkNotOpen;
    for (tries = 0; tries < 20u; ++tries) {
        BOOL took = linkTake();
        const INT32 rc = qcom_glink_send(&gLink, gChannel, frame, bytes);
        linkDrop(took);
        if (rc == QcomGlinkOk || rc != QcomGlinkAgain) return rc;
        (VOID)glinkService();
        IOSleep(1);
    }
    return QcomGlinkAgain;
}

/* One raw send with no gate, no poll and no retry. The QRTR credit path uses it from inside the
 * receive callback (where taking the gate again would be legal but polling would not), and
 * glinkService() uses it from the owner's thread for the credit it could not send earlier. */
INT32 glinkSendOnce(const UINT8 *frame, UINT32 bytes)
{
    if (gChannel == nullptr || gChannelUp == 0u) return QcomGlinkNotOpen;
    return qcom_glink_send(&gLink, gChannel, frame, bytes);
}

/* Step 9 of the round: the "IPCRTR" channel over the SMEM FIFOs.
 *
 * The one thing that must not happen here is a re-init of a live link: the FastRPC engine's
 * second channel rides this same QcomGlink, and zeroing the four SMEM descriptor words under it
 * would strand both channels (`qcom_glink_init` also resets our tx head). A repeated round --
 * `sensor.slpi see` while FastRPC is serving -- therefore only re-observes. */
INT32 glinkOpen(DaguSlpiProbeState *out, UINT32 startedMs)
{
    volatile UINT32 *desc;
    QcomGlinkFifo tx;
    QcomGlinkFifo rx;
    const QcomGlinkClient client = {glinkState, glinkReceive};
    BOOL latched = FALSE;

    if (!out->glinkItemsFound) {
        out->verdict = dagu_slpi_verdict(out);
        out->elapsedMs = (UINT32)(daguMs() - startedMs);
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "no GLINK items in the host-3 partition\n");
        return DaguSlpiNoGlink;
    }

    if ((__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) != 0u) && (gChannel != nullptr)) {
        LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "step 9: glink already live, keeping both channels\n");
        out->glinkOpened = true;
        {
            QcomGlinkStats stats = {};
            qcom_glink_stats(&gLink, gChannel, &stats);
            out->glinkVersionAcked = stats.version_acked;
            out->glinkOpenAcked = stats.open_acked;
            out->glinkRemoteOpen = stats.remote_open;
            out->glinkUp = stats.up;
            out->glinkLcid = gChannel->lcid;
            out->glinkRcid = gChannel->rcid;
            out->glinkTxPackets = stats.tx_packets;
            out->glinkRxPackets = stats.rx_packets;
        }
        out->stage = DaguSlpiStageGlink;
        latched = TRUE;
    }

    if (!latched) {
        desc = reinterpret_cast<volatile UINT32 *>(gSmemWindow.va + out->smemGlinkDescOff);
        {
            BOOL took = linkTake();
            desc[0] = 0u;
            desc[1] = 0u;
            desc[2] = 0u;
            desc[3] = 0u;
            daguMmioBarrierFull();
            linkDrop(took);
        }

        tx.head = &desc[1];
        tx.tail = &desc[0];
        tx.data = gSmemWindow.va + out->smemGlinkTxOff;
        tx.length = out->smemGlinkTxSize;
        rx.head = &desc[3];
        rx.tail = &desc[2];
        rx.data = nullptr;
        rx.length = 0u;
        {
            BOOL took = linkTake();
            qcom_glink_init(&gLink, tx, rx, glinkKick, nullptr);
            gChannel = qcom_glink_channel(&gLink, DAGU_SLPI_GLINK_CHANNEL,
                                          DAGU_SLPI_GLINK_INTENT_BYTES,
                                          DAGU_SLPI_GLINK_INTENT_COUNT, gIntentStorage, &client,
                                          nullptr, 1u);
            linkDrop(took);
        }
        if (!gChannel) {
            out->verdict = dagu_slpi_verdict(out);
            out->elapsedMs = (UINT32)(daguMs() - startedMs);
            LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "no GLINK channel slot for %s\n",
                      DAGU_SLPI_GLINK_CHANNEL);
            return DaguSlpiNoGlink;
        }
        out->glinkOpened = true;
        __atomic_store_n(&gLinkReady, 1u, __ATOMIC_RELEASE);
    }

    {
        const UINT32 opened = daguMs();
        for (;;) {
            QcomGlinkStats stats = {};
            (VOID)glinkService();
            qcom_glink_stats(&gLink, gChannel, &stats);
            out->glinkVersionAcked = stats.version_acked;
            out->glinkOpenAcked = stats.open_acked;
            out->glinkRemoteOpen = stats.remote_open;
            out->glinkUp = stats.up;
            out->glinkLcid = gChannel->lcid;
            out->glinkRcid = gChannel->rcid;
            if (stats.up != 0u) break;
            if ((UINT32)(daguMs() - opened) >= DAGU_SLPI_GLINK_OPEN_MS) break;
            IOSleep(DAGU_SLPI_QRTR_POLL_MS);
        }
    }
    out->stage = DaguSlpiStageGlink;
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
             "glink %s: up=%u ver=%u open=%u/%u lcid=%u rcid=%u\n", DAGU_SLPI_GLINK_CHANNEL,
             (unsigned)out->glinkUp, (unsigned)out->glinkVersionAcked,
             (unsigned)out->glinkOpenAcked, (unsigned)out->glinkRemoteOpen,
             (unsigned)out->glinkLcid, (unsigned)out->glinkRcid);
    /* The DSP opens every channel it serves in one burst right after VERSION_ACK, so this
     * line is the channel table of the whole subsystem: anything listed here was opened
     * before we registered it and is now parked in pending_remote[] until the owner claims
     * it (`unk=` is the same counter the status line prints as `iref`-style evidence). */
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI,
             "glink %s: unknown_opens=%u parked=%u names=\"%s\"\n", DAGU_SLPI_GLINK_CHANNEL,
             (unsigned)gLink.unknown_opens, (unsigned)parkedRemote(), gLink.unknown_names);
    return DaguSlpiOk;
}

/* ---------------------------------------------------------------------------------------------
 * QRTR answers: one HELLO and one NEW_LOOKUP(service 400), each in its own 52-byte frame.
 * ------------------------------------------------------------------------------------------- */
UINT8 gTxFrame[64] = {};

VOID sendHello(UINT32 dstNode)
{
    const INT32 bytes = qcom_qrtr_encode_hello(gTxFrame, sizeof(gTxFrame),
                                               DAGU_SLPI_QRTR_LOCAL_NODE, dstNode);
    if (bytes <= 0) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "qrtr hello encode rc=%d\n", (int)bytes);
        return;
    }
    if (glinkSend(gTxFrame, (UINT32)bytes) == QcomGlinkOk) {
        activeState()->helloReplySent = true;
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "qrtr: HELLO -> node %u sent\n", (unsigned)dstNode);
    }
}

VOID sendNewLookup(UINT32 dstNode, UINT32 service)
{
    const INT32 bytes = qcom_qrtr_encode_new_lookup(gTxFrame, sizeof(gTxFrame),
                                                    DAGU_SLPI_QRTR_LOCAL_NODE, dstNode, service,
                                                    0u);
    if (bytes <= 0) {
        LOG_WARN(TAG_SENSOR, SENSOR_SLPI, "qrtr lookup encode rc=%d\n", (int)bytes);
        return;
    }
    if (glinkSend(gTxFrame, (UINT32)bytes) == QcomGlinkOk) {
        DaguSlpiProbeState *st = activeState();
        st->newLookupSent = true;
        st->newLookupService = service;
        LOG_DEBUG(TAG_SENSOR, SENSOR_SLPI, "qrtr: NEW_LOOKUP service %u sent\n",
                  (unsigned)service);
    }
}

/* Polls the link for up to `timeoutMs`, stopping early when a frame arrives (wantFrames) or
 * `stopPred` says the owner wants out. `stepMs` is the cadence: the boot/probe rounds keep the
 * 5 ms default because they are bounded and short (a 12 s round is already the budget), while
 * the resident live stream passes 20 ms -- 50 wakeups/s instead of 200, and a stop request is
 * still noticed within one step. */
VOID pump(UINT32 timeoutMs, BOOL wantFrames, UINT32 stepMs, BOOL (*stopPred)(VOID))
{
    const UINT32 started = daguMs();
    const UINT32 step = (stepMs != 0u) ? stepMs : DAGU_SLPI_QRTR_POLL_MS;

    for (;;) {
        (VOID)glinkService();
        if (wantFrames && gQrtrSeen != 0u) return;
        if (stopPred != nullptr && stopPred()) return;
        if ((UINT32)(daguMs() - started) >= timeoutMs) return;
        IOSleep(step);
    }
}

} /* namespace dagu_slpi_internal */

/* ---------------------------------------------------------------------------------------------
 * S3-FastRPC Wave 1B: the shared-GLINK bridge
 *
 * These are the whole contract between the FastRPC engine (qcom/slpi/fastrpc) and the one
 * link this file owns. Each one is a thin, gate-wrapped call: the policy (when to boot, what to
 * open, how to retry) belongs to the engine, and the transport discipline (the gate, the SMEM
 * FIFO binding, the doorbell) belongs here. They stay extern "C" because they are declared in
 * DaguSlpiProbe.h -- the engine includes that header, not this file.
 * ------------------------------------------------------------------------------------------- */
using namespace dagu_slpi_internal;

/* Boots the SLPI through the S3-0 round when it is not up, then answers whether a usable GLINK
 * link with the "IPCRTR" channel exists. A round already in flight (a `sensor.slpi see` on the
 * console) is waited out rather than raced: the boot latch is one-shot per boot, so the caller
 * simply arrives a few hundred milliseconds later. */
INT32 dagu_slpi_ensure_booted(VOID)
{
    UINT32 attempt;

    for (attempt = 0u; attempt < 240u; ++attempt) {
        const BOOL live = (__atomic_load_n(&gBooted, __ATOMIC_ACQUIRE) != 0u) &&
                          (__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) != 0u) &&
                          (gChannel != nullptr);
        INT32 rc;

        if (live) return DaguSlpiOk;
        rc = probeRun(FALSE);
        if (rc == DaguSlpiBusy) {
            IOSleep(250);
            continue;
        }
        if (rc != DaguSlpiOk) {
            LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc bridge: boot rc=%d\n", (int)rc);
            return rc;
        }
        if ((__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) != 0u) && (gChannel != nullptr)) {
            return DaguSlpiOk;
        }
        /* The round completed but the channel never came up: a second round would only repeat
         * the same 12 s, so say so once. */
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc bridge: no glink %s after boot\n",
                  DAGU_SLPI_GLINK_CHANNEL);
        return DaguSlpiNoGlink;
    }
    return DaguSlpiBusy;
}

QcomGlinkChannel *dagu_slpi_glink_open_fastrpc(QcomGlinkClient client, UINT8 *intentBuf,
                                               UINT32 intentSize, UINT32 intentCount)
{
    QcomGlinkChannel *channel;
    BOOL took;

    if (gFastRpcChannel != nullptr) return gFastRpcChannel;   /* idempotent */
    if ((__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) == 0u) || (gChannel == nullptr)) {
        if (dagu_slpi_ensure_booted() != DaguSlpiOk) return nullptr;
    }
    if ((__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) == 0u) || (gChannel == nullptr)) {
        return nullptr;
    }
    took = linkTake();
    channel = qcom_glink_channel(&gLink, QCOM_FASTRPC_GLINK_CHANNEL, intentSize, intentCount,
                                 intentBuf, &client, nullptr, 1u);
    linkDrop(took);
    if (channel == nullptr) {
        LOG_ERROR(TAG_SENSOR, SENSOR_SLPI, "fastrpc bridge: no channel slot for %s\n",
                  QCOM_FASTRPC_GLINK_CHANNEL);
        return nullptr;
    }
    gFastRpcChannel = channel;
    LOG_INFO(TAG_SENSOR, SENSOR_SLPI, "fastrpc bridge: %s opened (%u x %u B)\n",
             QCOM_FASTRPC_GLINK_CHANNEL, (unsigned)intentCount, (unsigned)intentSize);
    return channel;
}

INT32 dagu_slpi_glink_send_fastrpc(const UINT8 *data, UINT32 len)
{
    UINT32 tries;

    if (gFastRpcChannel == nullptr) return QcomGlinkNotOpen;
    if (__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) == 0u) return QcomGlinkNotOpen;
    for (tries = 0u; tries < 20u; ++tries) {
        BOOL took = linkTake();
        const INT32 rc = qcom_glink_send(&gLink, gFastRpcChannel, data, len);
        linkDrop(took);
        if (rc == QcomGlinkOk || rc != QcomGlinkAgain) return rc;
        /* Not now (no free remote intent / no FIFO room): service the link, then retry. The
         * gate is dropped across the sleep on purpose -- it is a spin lock. */
        (VOID)glinkService();
        IOSleep(1);
    }
    return QcomGlinkAgain;
}

INT32 dagu_slpi_glink_poll(VOID)
{
    if (__atomic_load_n(&gLinkReady, __ATOMIC_ACQUIRE) == 0u) return QcomGlinkNotOpen;
    return glinkService();
}

/* One gated snapshot for the FastRPC engine's post-claim log line. Everything it returns is
 * copied out while the gate is held, so the caller never reads a half-updated channel. */
VOID dagu_slpi_glink_fastrpc_diag(QcomGlinkStats *statsOut, UINT32 *lcidOut, UINT32 *rcidOut,
                                 UINT32 *unkOpensOut, CHAR8 *unkNamesOut, UINTN unkNamesCap)
{
    BOOL took;
    UINTN i;

    if (statsOut != 0) {
        UINT8 *p = (UINT8 *)statsOut;
        for (i = 0u; i < sizeof(*statsOut); ++i) p[i] = 0u;
    }
    if (lcidOut != 0) *lcidOut = 0u;
    if (rcidOut != 0) *rcidOut = 0u;
    if (unkOpensOut != 0) *unkOpensOut = 0u;
    if (unkNamesOut != 0 && unkNamesCap != 0u) unkNamesOut[0] = '\0';

    took = linkTake();
    if (statsOut != 0) qcom_glink_stats(&gLink, gFastRpcChannel, statsOut);
    if (gFastRpcChannel != nullptr) {
        if (lcidOut != 0) *lcidOut = (UINT32)gFastRpcChannel->lcid;
        if (rcidOut != 0) *rcidOut = (UINT32)gFastRpcChannel->rcid;
    }
    if (unkOpensOut != 0) *unkOpensOut = gLink.unknown_opens;
    if (unkNamesOut != 0 && unkNamesCap != 0u) {
        for (i = 0u; i + 1u < unkNamesCap && i < (UINTN)QCOM_GLINK_UNKNOWN_NAMES; ++i) {
            unkNamesOut[i] = gLink.unknown_names[i];
            if (unkNamesOut[i] == '\0') break;
        }
        unkNamesOut[(i < unkNamesCap) ? i : (unkNamesCap - 1u)] = '\0';
    }
    linkDrop(took);
}

#endif /* DAGU_SLPI_KERNEL */

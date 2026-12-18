/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The ADSP boot sequence itself. DaguAdspLoad.h carries the step list and why each step exists;
 * this file is the code, in the same order, with the one rule that is easy to lose in a
 * refactor written down where it happens:
 *
 *   the carveout is unmapped before PAS_AUTH_AND_RESET, because the secure world locks the
 *   region when it authenticates and a live CPU mapping over it is a fault waiting to happen.
 *
 * This unit is kernel-only (IOKit, XNU threads). The SMC transport, the MDT parser and the whole
 * PAS sequence are package/_Qcom/scm (Wave 2): this file issues no SMC of its own, masks no
 * interrupts and owns no PAS step. Its globals are all zero-initialised POD - the windows, the
 * SMEM view, the FAT volume, the MDT image, the two bounce buffers and the metadata descriptor
 * pointer - so the object has no __GLOBAL__sub_I_* and no __DATA,__mod_init_func entry, which
 * scripts/dagu/dagu-media-audio.py asserts for every member of the archive. */
#include "types.h"
#include "DaguAdspLoad.h"
#include "../board/DaguAudioBoard.h"
#include "soc/Qcom/scm/QcomScm.h"      /* package/soc/Qcom/scm: SMC ids, IPCC doorbells */
#include "soc/Qcom/scm/QcomMdt.h"      /* package/soc/Qcom/scm: the MDT/PIL image parser */
#include "soc/Qcom/scm/QcomPas.h"      /* package/soc/Qcom/scm: the parameterised PAS loader */
#include "soc/Qcom/ipc/QcomSmem.h"     /* package/soc/Qcom/ipc: SMEM TOC/partition/item reader */
#include "soc/Qcom/ipc/QcomSmp2p.h"    /* package/soc/Qcom/ipc: the SMP2P item layout */
#include "soc/Qcom/ipc/QcomQmp.h"      /* package/soc/Qcom/ipc: the AOSS QMP mailbox */
#include "core/Common/fs/DaguFirmware.h" /* package/core/Common/fs: FAT32/FAT16 + split-image reader */
#include "core/Common/mmio/DaguMmio.h"   /* package/core/Common/mmio: the one register accessor */
#include "core/Common/time/DaguTime.h"   /* package/core/Common/time: the shared millisecond clock */
#include "DaguRpmhVote.h"
#include "debug/DebugUtil.h"

#if defined(DAGU_AUDIO_KERNEL)

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <string.h>

/* The GIC SPI hook the UFS driver also uses (package/NativeUfs-dagu/NativeUfs.cpp:1043). Its
 * second parameter is XNU's `bool`, which is the same arm64 type BOOL is in C++, so this
 * declaration is the same ABI. Weak: a kernel built without the armcpu carrier still links and
 * the boot polls instead of taking the interrupt. */
extern "C" IOReturn armcpu_spi_attach(UINT32 intid, bool enable, VOID (*handler)(VOID *),
                                     VOID *context, UINT32 *a, UINT64 *b)
    __attribute__((weak_import));

namespace {

/* ---------------------------------------------------------------------------------------------
 * Windows
 * ------------------------------------------------------------------------------------------- */
/* SMEM and IPCC stay mapped for the life of the kernel: the console, the doorbell helper and
 * wave 2's GLINK poll all work on these two. The rest are released as soon as their step ends. */
DaguMmioWindow gSmemWindow = DAGU_MMIO_WINDOW_INIT;
DaguMmioWindow gIpccWindow = DAGU_MMIO_WINDOW_INIT;
DaguMmioWindow gQmpWindow = DAGU_MMIO_WINDOW_INIT;
DaguMmioWindow gTcsrWindow = DAGU_MMIO_WINDOW_INIT;
DaguMmioWindow gCarveoutWindow = DAGU_MMIO_WINDOW_INIT;

/* ---------------------------------------------------------------------------------------------
 * SMEM: the APPS <-> ADSP partition (host 0 <-> host 2) under the TCSR hardware mutex.
 * ------------------------------------------------------------------------------------------- */
QcomSmem gSmem = {};             /* base = the SMEM window, size = DAGU_SMEM_SIZE */
QcomSmemPartition gPart = {};    /* the APPS <-> ADSP partition */
QcomSmp2p gSmp2p = {};           /* outbound item 429 ("master-kernel") */

/* Offset and size of an SMEM item of the ADSP partition, in image bytes. Read-only: the item
 * table is walked without the mutex, which is what the reference does for its find helper. */
INT32 smemItem(UINT16 item, UINT32 *offset, UINT32 *size)
{
    return qcom_smem_find(&gSmem, &gPart, item, offset, size);
}

/* ---------------------------------------------------------------------------------------------
 * IPCC doorbells
 * ------------------------------------------------------------------------------------------- */
constexpr UINT32 kEventSmp2p = 1u << 0;
constexpr UINT32 kEventGlink = 1u << 1;
constexpr UINT32 kEventAop = 1u << 2;
constexpr UINT32 kIpccDrainGuard = 32u;

volatile UINT32 gPendingEvents = 0u;

/* Reads and acknowledges every pending IPCC doorbell, returning the event bits they stood for.
 * Called from the interrupt handler and from every polling loop, so it has to be safe either
 * way: the RECV_ID read and the RECV_CLEAR write are what acknowledge the line. */
UINT32 ipccDrain(VOID)
{
    UINT32 events = 0u;
    if (!gIpccWindow.va) return 0u;
    for (UINT32 guard = 0; guard < kIpccDrainGuard; ++guard) {
        const UINT32 id = daguMmioVaRd32(gIpccWindow.va, QCOM_IPCC_RECV_ID);
        if (id == QCOM_IPCC_NONE) break;
        daguMmioVaWr32(gIpccWindow.va, QCOM_IPCC_RECV_CLEAR, id);
        if (id == QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P)) {
            events |= kEventSmp2p;
        } else if (id == QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            events |= kEventGlink;
        } else if (id == QcomIpccId(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            events |= kEventAop;
        }
    }
    if (events) __atomic_fetch_or(&gPendingEvents, events, __ATOMIC_ACQ_REL);
    return events;
}

/* The GIC handler: acknowledge the doorbells and record what they meant. The boot, the console
 * and wave 2 all poll too, so the handler never has to wake anything. */
VOID ipccInterrupt(VOID *context)
{
    (VOID)context;
    (VOID)ipccDrain();
}

/* ---------------------------------------------------------------------------------------------
 * Firmware: modem_a / modem / modem_b -> FAT32 -> image/adsp.mdt + image/adsp.bNN
 * ------------------------------------------------------------------------------------------- */
DaguFatVolume gVolume = {};
DaguFatFile gMdtFile = {};
DaguUfsFatCtx gFatCtx = {};   /* the LUN the mounted volume reads through */
QcomMdtImage gMdt = {};
UINT8 gMdtBuffer[DAGU_ADSP_MDT_BYTES] = {};
UINT8 gChunk[DAGU_ADSP_CHUNK_BYTES] = {};

INT32 mdtRead(void *context, UINT64 offset, void *to, BYTES length)
{
    (VOID)context;
    if (!to || offset > (UINT64)DAGU_ADSP_MDT_BYTES) return QcomMdtReadError;
    if ((UINT64)length > (UINT64)DAGU_ADSP_MDT_BYTES - offset) return QcomMdtReadError;
    memcpy(to, gMdtBuffer + (UINTN)offset, length);
    return 0;
}

/* Reads image/adsp.mdt and parses its ELF32 program headers. */
INT32 loadFirmwareHeaders(DaguAdspBootState *out)
{
    static const CHAR8 *const kPartitions[] = {"modem_a", "modem", "modem_b"};
    const CHAR8 *chosen = nullptr;

    /* modem_a is the A slot the boot loader uses; `modem` is the GPT name of the same region on
     * some flashes and modem_b is the fallback slot. The shared helper mounts the first candidate
     * whose FAT32 volume holds image/adsp.mdt. */
    if (!daguFirmwareUfsMountAndFind(&gVolume, &gFatCtx, kPartitions, ARRAY_SIZE(kPartitions),
                                     "image/adsp.mdt", &gMdtFile, &chosen) ||
        chosen == nullptr) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "no FAT32 image/adsp.mdt on modem_a/modem/modem_b\n");
        return DaguFatNotFound;
    }
    out->fatMounted = true;
    for (UINT32 index = 0; chosen[index] != 0 && index + 1u < DAGU_ADSP_PART_NAME; ++index) {
        out->firmwarePart[index] = chosen[index];
    }

    out->mdtFound = true;
    out->mdtBytes = gMdtFile.size;
    if (gMdtFile.size == 0u || gMdtFile.size > DAGU_ADSP_MDT_BYTES) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "adsp.mdt is %u bytes; buffer is %u\n",
                 (unsigned)gMdtFile.size, (unsigned)DAGU_ADSP_MDT_BYTES);
        return QcomMdtTooSmall;
    }
    if (dagu_fat_read_file(&gVolume, &gMdtFile, 0u, gMdtBuffer, gMdtFile.size) != DaguFatOk) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "adsp.mdt read failed (%u bytes)\n",
                 (unsigned)gMdtFile.size);
        return DaguFatIoError;
    }

    out->mdtRc = qcom_mdt_parse(&gMdt, gMdtFile.size, mdtRead, nullptr);
    if (out->mdtRc != QcomMdtOk) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "adsp.mdt parse rc=%d\n", (int)out->mdtRc);
        return out->mdtRc;
    }
    out->mdtMinPaddr = gMdt.min_paddr;
    out->mdtRelocSpan = gMdt.reloc_span;
    out->mdtPieces = qcom_mdt_piece_count(&gMdt);
    out->carveoutOk =
        qcom_mdt_check_carveout(&gMdt, DAGU_ADSP_CARVEOUT_PHYS, DAGU_ADSP_CARVEOUT_SIZE) ==
        QcomMdtOk;
    if (!out->carveoutOk) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP,
                  "adsp image does not fit the carveout: min=0x%llx span=0x%llx size=0x%llx\n",
                  (unsigned long long)gMdt.min_paddr,
                  (unsigned long long)gMdt.reloc_span,
                  (unsigned long long)DAGU_ADSP_CARVEOUT_SIZE);
        return QcomMdtNoSpace;
    }
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "adsp.mdt %u B part=%s pieces=%u min=0x%llx span=0x%llx\n",
              (unsigned)out->mdtBytes, out->firmwarePart, (unsigned)out->mdtPieces,
              (unsigned long long)out->mdtMinPaddr, (unsigned long long)out->mdtRelocSpan);
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * SMP2P inbound item: item 443, entry "slave-kernel", bits FATAL/READY/HANDOVER.
 * ------------------------------------------------------------------------------------------- */
UINT32 gSlaveInOffset = 0u;
UINT32 gSlaveInSize = 0u;

/* Reads the current bits of "slave-kernel". Returns 1 with *bits set when the item exists and is
 * a valid SMP2P item, 0 when the ADSP has not published it yet or has not finished writing it. */
INT32 smp2pSlaveBits(UINT32 *bits)
{
    UINT32 offset = 0u;
    UINT32 size = 0u;
    if (!qcom_smp2p_read_smem_entry(&gSmem, &gPart, (UINT16)DAGU_SMP2P_ITEM_IN,
                                   (UINT16)DAGU_SMEM_HOST_APPS, (UINT16)DAGU_SMEM_HOST_ADSP,
                                   DAGU_SMP2P_ENTRY_IN, bits, &offset, &size)) {
        return 0;
    }
    gSlaveInOffset = offset;
    gSlaveInSize = size;
    return 1;
}

/* Item 423 (ADSP crash reason, in the global partition): 48 printable bytes, NUL terminated.
 * Returns TRUE when the item holds something, so the poll can stop on the first crash. */
BOOL readCrashReason(DaguAdspBootState *out)
{
    UINT32 raw = 0u;
    const BOOL found = qcom_smem_crash_reason(
        &gSmem, (UINT16)DAGU_SMEM_ITEM_ADSP_CRASH, out->crashReason,
        (UINT32)sizeof(out->crashReason), &raw);
    out->crashPresent = (raw != 0u);
    out->crashSize = raw;
    return found;
}

/* ---------------------------------------------------------------------------------------------
 * QMP kick and the SMP2P ring: both are IPCC doorbells.
 * ------------------------------------------------------------------------------------------- */
VOID qmpKick(VOID *context)
{
    (VOID)context;
    dagu_audio_ipcc_ring(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP);
}

VOID ringSmp2p(VOID)
{
    dagu_audio_ipcc_ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P);
}


/* ---------------------------------------------------------------------------------------------
 * The record of the boot and its two locks. `gBooted` makes a repeat call cheap; `gBusy` keeps a
 * second caller out while the first is inside the sequence (two POST votes on one TCS would
 * interleave badly).
 * ------------------------------------------------------------------------------------------- */
DaguAdspBootState gBootState = {};
volatile UINT32 gBooted = 0u;
volatile UINT32 gBusy = 0u;

/* ---------------------------------------------------------------------------------------------
 * Step 5: AOSS QMP handshake and the load_state message.
 *
 * The text is the reference board's, verbatim (J716fAdspProbe.cpp:744): the AOP parses this
 * key/value form without quotes and with the resource named in `res`, so
 * "{class: image, res: load_state, name: adsp, val: on}" is the only accepted spelling - a
 * JSON-shaped variant is a different protocol and the AOP ignores it.
 * ------------------------------------------------------------------------------------------- */
constexpr CHAR8 kQmpLoadState[] = "{class: image, res: load_state, name: adsp, val: on}";

/* The three callbacks qcom_qmp_send_blocking() drives the mailbox with: the same IPCC drain and
 * the same 2 ms slice the hand-written loop used, plus the shared monotonic clock. */
VOID ipccDrainPoll(VOID *context)
{
    (VOID)context;
    (VOID)ipccDrain();
}

UINT32 qmpNowMs(VOID *context)
{
    (VOID)context;
    return daguMs();
}

VOID qmpSleepMs(VOID *context, UINT32 ms)
{
    (VOID)context;
    IOSleep(ms);
}

INT32 qmpLoadState(DaguAdspBootState *out)
{
    if (!gQmpWindow.va) return -12;

    QcomQmpSendOpts opts = {};
    opts.kick = qmpKick;
    opts.poll = ipccDrainPoll;
    opts.now_ms = qmpNowMs;
    opts.sleep_ms = qmpSleepMs;
    opts.context = nullptr;
    opts.open_timeout_ms = DAGU_ADSP_QMP_OPEN_MS;
    opts.send_timeout_ms = DAGU_ADSP_QMP_SEND_MS;
    /* The boot always re-states load_state: an already-open channel is still sent on. */
    opts.skip_if_open = false;

    BOOL wasOpen = false;
    const INT32 rc = qcom_qmp_send_blocking(reinterpret_cast<volatile UINT32 *>(gQmpWindow.va),
                                            DAGU_AOSS_QMP_SIZE, kQmpLoadState, &opts, &wasOpen,
                                            &out->qmpMagic);
    (VOID)wasOpen;
    out->qmpRc = rc;
    if (rc == 0) out->qmpOk = true;
    return rc;
}

/* ---------------------------------------------------------------------------------------------
 * Steps 7-10: metadata, PAS_INIT_IMAGE, PAS_MEM_SETUP, the carveout, PAS_AUTH_AND_RESET.
 *
 * All four are one call into package/_Qcom/scm/QcomPas.cpp with kQcomPasAdspPolicy, the measured
 * ADSP configuration (QcomPas.h lists the four axes and which consumer each value came from).
 * This file now supplies only the things that need IOKit and this board's storage:
 *
 *   allocMeta   a < 4 GiB physically contiguous DMA buffer for the metadata blob
 *               (header part + hash segment). kQcomPasAdspPolicy retains it past AUTH, so its
 *               life-cycle is this file's: PAS_INIT_IMAGE .. PAS_AUTH_AND_RESET, released by
 *               releaseMetadata() the moment qcomPasLoad() returns (success or failure).
 *   mapCarveout one write-combined mapping of the 37 MiB carveout. QcomPas writes every piece
 *               through it and RELEASES it before PAS_AUTH_AND_RESET - the rule that used to be a
 *               comment here is now enforced inside the shared loader.
 *   copySegment image/adsp.bNN of one program-header index, read through the FAT volume in 64 KiB
 *               chunks (gChunk) and copied straight into the carveout mapping.
 *   cleanDcache one PoC clean per region (metadata, then the whole span), the same dc civac loop.
 * ------------------------------------------------------------------------------------------- */

/* The metadata descriptor lives from PAS_INIT_IMAGE until the AUTH call has returned. */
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
    /* A retried load must not keep the previous range mapped: unmap first, then take the window
     * (the map is one range per lifetime, and the loader maps the carveout once per attempt). */
    daguMmioUnmap(&gCarveoutWindow);
    if (!daguMmioMapOnce(&gCarveoutWindow, pa, (UINT32)size, DAGU_MMIO_CACHE_WC)) {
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
    (VOID)context;
    IOBufferMemoryDescriptor *descriptor = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        (IOByteCount)bytes, 0xFFFFFFF000ULL);
    if (!descriptor || descriptor->prepare() != kIOReturnSuccess) {
        if (descriptor) descriptor->release();
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "metadata buffer %llu B alloc failed\n",
                  (unsigned long long)bytes);
        return -1;
    }
    UINT8 *va = static_cast<UINT8 *>(descriptor->getBytesNoCopy());
    const UINT64 pa = (UINT64)descriptor->getPhysicalSegment(0, nullptr);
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

/* retainMeta means the loader does not free it; this is the caller's side of that contract. */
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
        /* dc civac requires a virtual address; never pass a physical address to it. */
        daguMmioBarrierFull();
    }
}

VOID pasBarrier(VOID *context)
{
    (VOID)context;
    daguMmioBarrierFull();
}

/* One PT_LOAD piece: the file must hold it (a larger file is read up to p_filesz only, the
 * request_firmware_into_buf rule), and the read is chunked through gChunk so no piece size can
 * overflow the stack. */
INT32 pasCopySegment(VOID *context, UINT32 index, UINT64 offset, UINT8 *dst, UINT64 len)
{
    DaguAdspBootState *out = static_cast<DaguAdspBootState *>(context);
    QcomMdtPiece piece = {};
    CHAR8 path[20] = {};

    if (!dst) return -1;
    if (qcom_mdt_piece_layout(&gMdt, index, &piece) != QcomMdtOk) return -1;
    if (piece.file_size == 0u || offset > piece.file_size || len > piece.file_size - offset) {
        return -1;
    }
    if (!daguFirmwareFormatSegmentPath("image/adsp", index, path, (UINT32)sizeof(path))) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "segment %u: no b%02u file name\n", (unsigned)index,
                  (unsigned)index);
        return -1;
    }
    DaguFatFile segment = {};
    if (dagu_fat_find_path(&gVolume, path, &segment) != DaguFatOk) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "segment %u: %s missing\n", (unsigned)index, path);
        return -1;
    }
    if (segment.size < piece.file_size) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "%s is %u B, the header says %u\n", path,
                  (unsigned)segment.size, (unsigned)piece.file_size);
        return -1;
    }
    if (daguFirmwareCopyFileChunked(&gVolume, &segment, offset, dst, len, gChunk,
                                    DAGU_ADSP_CHUNK_BYTES) != DAGU_FW_OK) {
        return -1;
    }
    if (out) out->segmentBytes += len;
    return 0;
}

/* Which step a QcomPas refusal belongs to, so `stage` keeps saying both where the boot got to
 * and where it stopped (DaguAdspStage*, negated by failAt). */
INT32 pasStageFor(INT32 status)
{
    switch (status) {
    case QcomPasScmMemSetup:
        return DaguAdspStageMemSetup;
    case QcomPasOutOfRange:
    case QcomPasSegmentMissing:
        return DaguAdspStageLoaded;
    case QcomPasScmAuthAndReset:
        return DaguAdspStageStarted;
    default:
        return DaguAdspStageMeta;
    }
}

/* The single PAS sequence. Fills the telemetry from the per-step diagnostics the result carries,
 * so a log still says which PAS command refused and how many INTERRUPTED resumes it needed. */
INT32 loadImage(DaguAdspBootState *out)
{
    QcomPasMemOps ops = {};
    QcomPasSource source = {};
    QcomPasRequest request = {};
    QcomPasResult result = {};
    const UINT64 metaBlob = qcom_mdt_metadata_size(&gMdt);
    INT32 rc;

    out->metaBytes = metaBlob;
    /* The metadata blob is the header part plus the hash segment. DAGU_ADSP_META_MAX is the
     * buffer cap this board has always used; QcomPas refuses anything larger itself. */
    if (metaBlob == 0u || metaBlob > DAGU_ADSP_META_MAX) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "metadata blob %llu B (max %u)\n",
                  (unsigned long long)metaBlob, (unsigned)DAGU_ADSP_META_MAX);
        return QcomPasMetaTooLarge;
    }

    ops.mapCarveout = pasMapCarveout;
    ops.unmapCarveout = pasUnmapCarveout;
    ops.allocMeta = pasAllocMeta;
    ops.freeMeta = pasFreeMeta;
    ops.cleanDcache = pasCleanDcache;
    ops.barrier = pasBarrier;

    /* Split firmware: the header part comes from the .mdt buffer this unit read, the hash and the
     * pieces from the volume. kQcomPasAdspPolicy keeps the metadata, so the release is ours. */
    source.read = mdtRead;
    source.readContext = nullptr;
    source.copySegment = pasCopySegment;
    source.segmentContext = out;

    request.image = &gMdt;
    request.source = &source;
    request.policy = &kQcomPasAdspPolicy;
    request.pasId = DAGU_ADSP_PAS_ID;
    request.carveoutPa = DAGU_ADSP_CARVEOUT_PHYS;
    request.carveoutSize = DAGU_ADSP_CARVEOUT_SIZE;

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
                                : (UINT32)DAGU_ADSP_CARVEOUT_SIZE;
    out->segmentsLoaded = result.segments;
    out->carveoutUnmapped = (gCarveoutWindow.va == nullptr);

    if (rc != QcomPasOk) {
        LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "PAS load refused: %s (%d) span=0x%llx segments=%u\n",
                  qcomPasStatusName(rc), (int)rc, (unsigned long long)result.imageSpan,
                  (unsigned)result.segments);
        return rc;
    }

    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "PAS_INIT_IMAGE meta 0x%llx+0x%llx (%llu B)\n",
              (unsigned long long)out->metaPa, (unsigned long long)result.metaBytes,
              (unsigned long long)metaBlob);
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "PAS_MEM_SETUP 0x%llx+0x%llx\n",
              (unsigned long long)DAGU_ADSP_CARVEOUT_PHYS,
              (unsigned long long)DAGU_ADSP_CARVEOUT_SIZE);
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "carveout: %u segments, %llu B, span=0x%llx unmapped=%u\n",
              (unsigned)out->segmentsLoaded, (unsigned long long)out->segmentBytes,
              (unsigned long long)result.imageSpan, out->carveoutUnmapped ? 1u : 0u);
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * Step 11: the SMEM GLINK items, so wave 2 opens QcomGlink on the window already mapped here.
 * 478 is the descriptor, 479 our FIFO (APPS -> ADSP) and 480 the ADSP's (ADSP -> APPS); the two
 * FIFOs are what the transport needs, so they decide `glinkItemsFound`.
 * ------------------------------------------------------------------------------------------- */
VOID probeGlinkItems(DaguAdspBootState *out)
{
    UINT32 offset = 0u;
    UINT32 size = 0u;
    if (smemItem((UINT16)DAGU_GLINK_ITEM_DESC, &offset, &size) == QcomSmemOk) {
        out->smemGlinkDescOff = offset;
        out->smemGlinkDescSize = size;
    }
    BOOL tx = false;
    if (smemItem((UINT16)DAGU_GLINK_ITEM_TX, &offset, &size) == QcomSmemOk) {
        out->smemGlinkTxOff = offset;
        out->smemGlinkTxSize = size;
        tx = size != 0u;
    }
    BOOL rx = false;
    if (smemItem((UINT16)DAGU_GLINK_ITEM_RX, &offset, &size) == QcomSmemOk) {
        out->smemGlinkRxOff = offset;
        out->smemGlinkRxSize = size;
        rx = size != 0u;
    }
    out->glinkItemsFound = tx && rx;
    LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "glink items desc=%u/%u tx=%u/%u rx=%u/%u\n",
              (unsigned)out->smemGlinkDescOff, (unsigned)out->smemGlinkDescSize,
              (unsigned)out->smemGlinkTxOff, (unsigned)out->smemGlinkTxSize,
              (unsigned)out->smemGlinkRxOff, (unsigned)out->smemGlinkRxSize);
}

/* ---------------------------------------------------------------------------------------------
 * Step 11: wait for "slave-kernel" to go READY, and take HANDOVER when it comes.
 *
 * READY is the success condition (the ADSP is up and answering); HANDOVER only decides whether
 * the proxy votes are dropped. FATAL, or a non-empty crash reason, aborts immediately - a boot
 * that fails here would otherwise wait out the whole timeout for nothing.
 * ------------------------------------------------------------------------------------------- */
INT32 waitForSlave(DaguAdspBootState *out, UINT32 startedMs)
{
    for (;;) {
        (VOID)ipccDrain();
        out->pollRounds++;

        UINT32 bits = 0u;
        if (smp2pSlaveBits(&bits)) {
            out->smp2pBits = bits;
            if ((bits & DAGU_SMP2P_BIT_FATAL) != 0u) {
                (VOID)readCrashReason(out);
                LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "adsp FATAL bit (0x%x)\n", (unsigned)bits);
                return -5;
            }
            if ((bits & DAGU_SMP2P_BIT_READY) != 0u) {
                if (!out->smp2pReady) {
                    out->smp2pReady = true;
                    out->bootMs = (UINT32)(daguMs() - startedMs);
                }
                if ((bits & DAGU_SMP2P_BIT_HANDOVER) != 0u) {
                    out->smp2pHandover = true;
                    return 0;
                }
            }
        }

        /* A crash reason can be published before any bit this poll watches for. */
        if (readCrashReason(out) && out->crashReason[0] != 0) {
            LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "adsp crash reason \"%s\"\n", out->crashReason);
            return -5;
        }

        if ((UINT32)(daguMs() - startedMs) >= DAGU_ADSP_BOOT_TIMEOUT_MS) break;
        IOSleep(DAGU_ADSP_POLL_MS);
    }

    if (out->smp2pReady) return 0; /* READY without HANDOVER is still an ADSP that came up */
    (VOID)readCrashReason(out);
    LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "adsp not ready in %u ms (bits=0x%x rounds=%u)\n",
              (unsigned)DAGU_ADSP_BOOT_TIMEOUT_MS, (unsigned)out->smp2pBits,
              (unsigned)out->pollRounds);
    return -110;
}

/* One failure bookkeeping point for the whole sequence. */
INT32 failAt(DaguAdspBootState *out, INT32 stage, INT32 rc)
{
    out->stage = -stage;
    out->rc = rc;
    LOG_ERROR(TAG_AUDIO, AUDIO_ADSP, "adsp boot failed at step %d rc=%d\n", (int)stage, (int)rc);
    return rc;
}

} /* namespace */

/* ---------------------------------------------------------------------------------------------
 * Public entry points
 * ------------------------------------------------------------------------------------------- */

VOID dagu_audio_ipcc_ring(UINT32 client, UINT32 signal)
{
    /* package/soc/Qcom/scm: the one doorbell write, with its barriers and its NULL check. */
    qcom_ipcc_ring(gIpccWindow.va, client, signal);
}

volatile UINT8 *dagu_audio_adsp_smem_window(VOID)
{
    return gSmemWindow.va;
}

volatile UINT8 *dagu_audio_adsp_ipcc_window(VOID)
{
    return gIpccWindow.va;
}

INT32 dagu_audio_adsp_get_smem_glink(UINT32 *rx_off, UINT32 *rx_size, UINT32 *tx_off,
                                     UINT32 *tx_size)
{
    const DaguAdspBootState *state = &gBootState;
    if (!state->glinkItemsFound) return -1;
    if (rx_off) *rx_off = state->smemGlinkRxOff;
    if (rx_size) *rx_size = state->smemGlinkRxSize;
    if (tx_off) *tx_off = state->smemGlinkTxOff;
    if (tx_size) *tx_size = state->smemGlinkTxSize;
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * The boot itself, in the order DaguAdspLoad.h documents.
 * ------------------------------------------------------------------------------------------- */
namespace {

INT32 bootLocked(DaguAdspBootState *out)
{
    INT32 rc = 0;

    /* ---- 1. windows ---- */
    if (!daguMmioMapOnce(&gSmemWindow, DAGU_SMEM_PHYS, (UINT32)DAGU_SMEM_SIZE,
                         DAGU_MMIO_CACHE_INHIBIT)) {
        return failAt(out, DaguAdspStageMapped, -12);
    }
    out->smemMapped = true;
    gSmem.base = gSmemWindow.va;
    gSmem.size = (UINT32)DAGU_SMEM_SIZE;

    /* The TCSR mutex is required to allocate an SMEM item; without the window this cannot be
     * done safely, so it is a hard requirement here (unlike the read-only survey, which
     * downgrades to a best-effort walk). */
    out->tcsrMapped = daguMmioMapOnce(&gTcsrWindow, DAGU_TCSR_MUTEX_BASE, 0x4000u,
                                      DAGU_MMIO_CACHE_INHIBIT);
    if (!out->tcsrMapped) return failAt(out, DaguAdspStageMapped, -12);
    if (!daguMmioMapOnce(&gIpccWindow, DAGU_IPCC_PHYS, (UINT32)DAGU_IPCC_SIZE,
                         DAGU_MMIO_CACHE_INHIBIT)) {
        return failAt(out, DaguAdspStageMapped, -12);
    }
    out->ipccMapped = true;
    out->qmpMapped = daguMmioMapOnce(&gQmpWindow, DAGU_AOSS_QMP_PHYS, (UINT32)DAGU_AOSS_QMP_SIZE,
                                     DAGU_MMIO_CACHE_INHIBIT);
    out->stage = DaguAdspStageMapped;

    /* ---- 2. firmware ---- */
    out->ufsSymbols = (native_ufs_part_find != nullptr) && (native_ufs_part_read != nullptr);
    if (!out->ufsSymbols) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "UFS partition reader not linked\n");
        return failAt(out, DaguAdspStageFirmware, -38);
    }
    rc = loadFirmwareHeaders(out);
    if (rc != 0) return failAt(out, DaguAdspStageFirmware, rc);
    out->stage = DaguAdspStageFirmware;

    /* ---- 3. SMP2P outbound item 429 ---- */
    out->smp2pRc = qcom_smem_partition(&gSmem, (UINT16)DAGU_SMEM_HOST_APPS,
                                       (UINT16)DAGU_SMEM_HOST_ADSP, &gPart);
    if (out->smp2pRc != QcomSmemOk) return failAt(out, DaguAdspStageSmp2p, out->smp2pRc);

    if (!qcom_smem_hw_lock(gTcsrWindow.va, (UINT32)DAGU_TCSR_MUTEX_STRIDE,
                           DAGU_TCSR_MUTEX_SMEM_INDEX, QCOM_TCSR_MUTEX_TRIES,
                           QCOM_TCSR_MUTEX_DELAY_US, IODelay, &out->smemMutexWaits)) {
        return failAt(out, DaguAdspStageSmp2p, -16);
    }
    out->smemMutexTaken = true;
    const INT32 allocRc = qcom_smem_alloc(&gSmem, &gPart, (UINT16)DAGU_SMP2P_ITEM_OUT,
                                          QCOM_SMP2P_ITEM_BYTES);
    qcom_smem_hw_unlock(gTcsrWindow.va, (UINT32)DAGU_TCSR_MUTEX_STRIDE,
                        DAGU_TCSR_MUTEX_SMEM_INDEX);
    if (allocRc != QcomSmemOk && allocRc != QcomSmemExists) {
        return failAt(out, DaguAdspStageSmp2p, allocRc);
    }

    UINT32 offset = 0u;
    UINT32 size = 0u;
    if (smemItem((UINT16)DAGU_SMP2P_ITEM_OUT, &offset, &size) != QcomSmemOk ||
        size < QCOM_SMP2P_ITEM_BYTES) {
        return failAt(out, DaguAdspStageSmp2p, -2);
    }
    out->smp2pOutOffset = offset;
    out->smp2pOutSize = size;
    /* The version word is written last, so the ADSP never sees a half-made item. */
    qcom_smp2p_init_out(&gSmp2p, reinterpret_cast<volatile UINT32 *>(gSmemWindow.va + offset),
                        (UINT16)DAGU_SMEM_HOST_APPS, (UINT16)DAGU_SMEM_HOST_ADSP);
    if (qcom_smp2p_add_entry(&gSmp2p, DAGU_SMP2P_ENTRY_OUT) < 0) {
        return failAt(out, DaguAdspStageSmp2p, -28);
    }
    out->smp2pOutReady = true;
    out->stage = DaguAdspStageSmp2p;

    /* ---- 4. doorbells ---- */
    daguMmioVaWr32(gIpccWindow.va, QCOM_IPCC_RECV_ENABLE,
                   QcomIpccId(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP));
    daguMmioVaWr32(gIpccWindow.va, QCOM_IPCC_RECV_ENABLE,
                   QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P));
    daguMmioVaWr32(gIpccWindow.va, QCOM_IPCC_RECV_ENABLE,
                   QcomIpccId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP));
    daguMmioBarrierFull();
    out->ipccArmed = true;

    /* GIC SPI 229 (INTID 261). Without the armcpu carrier the boot still works: every loop here
     * polls, and the handler exists only to acknowledge the line. */
    if (armcpu_spi_attach != nullptr) {
        const IOReturn attached =
            armcpu_spi_attach(DAGU_IPCC_INTID, false, ipccInterrupt, nullptr, nullptr, nullptr);
        out->spiAttached = (attached == kIOReturnSuccess);
        if (!out->spiAttached) {
            LOG_DEBUG(TAG_AUDIO, AUDIO_ADSP, "armcpu_spi_attach(%u) rc=%d; polling\n",
                      (unsigned)DAGU_IPCC_INTID, (int)attached);
        }
    }
    ringSmp2p();
    out->stage = DaguAdspStageDoorbells;

    /* ---- 5. AOSS QMP load_state (best effort, as in the reference) ---- */
    rc = qmpLoadState(out);
    if (rc != 0) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "AOSS QMP load_state rc=%d (continuing)\n", (int)rc);
    }
    out->stage = DaguAdspStageQmp;

    /* ---- 6. command database and the TCS 1 proxy vote (also best effort) ---- */
    (VOID)dagu_audio_cmddb_survey(&out->cmddb);
    if (out->cmddb.ready) {
        out->lcxIndex = out->cmddb.turboLcxIndex;
        out->lmxIndex = out->cmddb.turboLmxIndex;
        out->rpmhRc = dagu_audio_rpmh_vote_adsp(&out->cmddb, true);
        out->rpmhOk = (out->rpmhRc == 0);
        if (!out->rpmhOk) {
            LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "proxy vote lcx=%u lmx=%u rc=%d (continuing)\n",
                     (unsigned)out->lcxIndex, (unsigned)out->lmxIndex, (int)out->rpmhRc);
        }
    } else {
        out->rpmhRc = out->cmddb.rc;
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "cmd-db not usable rc=%d (no proxy vote)\n",
                 (int)out->cmddb.rc);
    }
    out->stage = DaguAdspStageRails;

    /* ---- 7-10. metadata, PAS_INIT_IMAGE, PAS_MEM_SETUP, the carveout and PAS_AUTH_AND_RESET:
     * one qcomPasLoad() with kQcomPasAdspPolicy. The mapping is released inside the loader, before
     * the AUTH call, and the metadata (retainMeta) is released by loadImage() when it returns. ---- */
    const UINT32 startedMs = daguMs();
    rc = loadImage(out);
    if (rc != 0) return failAt(out, pasStageFor(rc), rc);
    out->stage = DaguAdspStageStarted;

    /* ---- 11. the ADSP's answer, then the GLINK items it published ---- */
    rc = waitForSlave(out, startedMs);
    probeGlinkItems(out);
    if (rc != 0) return failAt(out, DaguAdspStageUp, rc);
    out->stage = DaguAdspStageUp;

    /* ---- 12. HANDOVER: drop the two proxy votes, the ADSP owns the rails now ---- */
    if (out->smp2pHandover && out->cmddb.ready) {
        out->unvoted = dagu_audio_rpmh_vote_adsp(&out->cmddb, false) == 0;
    }

    out->rc = 0;
    LOG_INFO(TAG_AUDIO, AUDIO_ADSP,
             "adsp up: %u ms, %u segments/%llu B, pas=%d,%d,%d smp2p=0x%x spi=%u glink=%u "
             "desc=%u/%u rx=%u/%u tx=%u/%u\n",
             (unsigned)out->bootMs, (unsigned)out->segmentsLoaded,
             (unsigned long long)out->segmentBytes, (int)out->pasInitRc, (int)out->pasMemRc,
             (int)out->pasAuthRc, (unsigned)out->smp2pBits, out->spiAttached ? 1u : 0u,
             out->glinkItemsFound ? 1u : 0u, (unsigned)out->smemGlinkDescOff,
             (unsigned)out->smemGlinkDescSize, (unsigned)out->smemGlinkRxOff,
             (unsigned)out->smemGlinkRxSize, (unsigned)out->smemGlinkTxOff,
             (unsigned)out->smemGlinkTxSize);
    return 0;
}

} /* namespace */

INT32 dagu_audio_adsp_boot(DaguAdspBootState *out)
{
    if (!out) return DaguAdspArgument;
    memset(out, 0, sizeof(*out));
    out->stage = DaguAdspStageIdle;

    /* Idempotent: an ADSP that is already up answers from the record, without a register write
     * (a second PAS_AUTH_AND_RESET would reset a running ADSP). */
    if (__atomic_load_n(&gBooted, __ATOMIC_ACQUIRE) != 0u) {
        *out = gBootState;
        return 0;
    }
    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return DaguAdspBusy;

    const INT32 rc = bootLocked(out);
    if (rc == 0) {
        gBootState = *out;
        __atomic_store_n(&gBooted, 1u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    return rc;
}

BOOL dagu_audio_adsp_booted(VOID)
{
    return __atomic_load_n(&gBooted, __ATOMIC_ACQUIRE) != 0u;
}

const DaguAdspBootState *dagu_audio_adsp_last_boot(VOID)
{
    return &gBootState;
}

/* PAS_SHUTDOWN for the ADSP: the step D4-3 recorded as missing. It is the counterpart of
 * PAS_AUTH_AND_RESET and the only safe way to clear a wedged/partially-loaded ADSP before a retry
 * (an AUTH_AND_RESET over a remote that still owns its region is what the secure world refuses
 * with -EBUSY). The call itself is qcomPasShutdown() in package/_Qcom/scm/QcomPas.cpp; this wrapper
 * owns the two pieces of state that go with a boot: the retained metadata descriptor and the
 * "booted" latch, so a later dagu_audio_adsp_boot() really re-runs the sequence instead of
 * answering from a record that no longer describes the hardware. */
INT32 dagu_audio_adsp_shutdown(VOID)
{
    const INT32 rc = qcomPasShutdown(DAGU_ADSP_PAS_ID, nullptr, nullptr);
    releaseMetadata();
    if (rc != QcomPasOk) {
        LOG_WARN(TAG_AUDIO, AUDIO_ADSP, "PAS_SHUTDOWN(1) rc=%d (%s)\n", (int)rc,
                 qcomPasStatusName(rc));
        return rc;
    }
    __atomic_store_n(&gBooted, 0u, __ATOMIC_RELEASE);
    gBootState = {};
    LOG_INFO(TAG_AUDIO, AUDIO_ADSP, "adsp down: PAS_SHUTDOWN(1) ok\n");
    return QcomPasOk;
}

#endif /* DAGU_AUDIO_KERNEL */

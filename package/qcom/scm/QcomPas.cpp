/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QcomPas.cpp - the parameterised PIL/PAS image loader. See QcomPas.h for what the four policy
 * axes mean and which consumer uses which value.
 *
 * Shape of the sequence (fixed; only the policy varies):
 *
 *   1. validate the request, the policy and the carveout
 *   2. decide placement (base + effective relocatable) from placePolicy, then range-check EVERY
 *      loadable piece against the usable end of the carveout (which is the metadata start when the
 *      metadata is carved out of the carveout tail) - before a single byte is written
 *   3. map the carveout ONCE (write-combine); the fallback when the backend cannot map is
 *      writeRange/zeroRange, which is what a host test uses
 *   4. build the metadata blob (header part + hash segment), zero-padded to a page, clean it to PoC
 *   5. PAS_INIT_IMAGE
 *   6. PAS_MEM_SETUP, per memSetupPolicy
 *   7. copy every PT_LOAD piece with one memcpy (plus one memset for its .bss), sum p_memsz
 *   8. barrier / PoC clean of the carveout
 *   9. UNMAP the carveout - before auth, so TrustZone locking the region cannot fault on a
 *      surviving kernel mapping
 *  10. PAS_AUTH_AND_RESET
 *
 * Every step that can fail returns the QcomPas* code that says which one refused, and a failed
 * load leaves nothing mapped. No logging (the consumers log; this unit must stay usable from a
 * host test), no allocation besides the metadata buffer through the caller's hook, no statics
 * with initialisers. */
#include "QcomPas.h"
#include "QcomScm.h"

/* The only file-scope object is this .bss chunk: the staging buffer for a backend that cannot map
 * the carveout. 4 KiB keeps the ADSP/FAT chunked read path and the video table copy on the same
 * code. No initialiser, so no __GLOBAL__sub_I_* and no __mod_init_func slot. */
#define QCOM_PAS_CHUNK_BYTES 0x1000u
static UINT8 g_pasChunk[QCOM_PAS_CHUNK_BYTES];

/* A step refused: either the source was short (the caller maps it to a QcomPas* code) or the
 * monitor/PAS wrapper failed. */
#define QCOM_PAS_INTERNAL_SCM (-100)

/* ---- the three measured configurations ------------------------------------------------------ */
/* GPU ZAP, PAS 13: metadata in a < 4 GiB DMA buffer that the consumer keeps (its descriptor lives
 * until A650Zap's destructor), MEM_SETUP only for a relocatable image with the page-aligned
 * end-of-image span, absolute placement for a fixed image, write-combined barrier flush. */
extern "C" const QcomPasPolicy kQcomPasZapPolicy = {
    QCOM_PAS_META_ALLOC_DMA32, QCOM_PAS_MEM_SETUP_IF_RELOC, QCOM_PAS_PLACE_RELOC_OR_ABS,
    QCOM_PAS_BSS_ZERO_PER_SEGMENT, QCOM_PAS_SPAN_ALIGN_END, QCOM_PAS_CLEAN_BARRIER, 0u, true};

/* Video, PAS 9: 64 KiB metadata reserve at the carveout tail, the pre-linked-or-relocatable rule,
 * the span measured from the placement base (Iris2Pas: align_up(hi - base, 4K)). */
extern "C" const QcomPasPolicy kQcomPasVenusPolicy = {
    QCOM_PAS_META_CARVEOUT_TAIL, QCOM_PAS_MEM_SETUP_IF_RELOC,
    QCOM_PAS_PLACE_ABS_IF_INSIDE_ELSE_RELOC, QCOM_PAS_BSS_ZERO_PER_SEGMENT,
    QCOM_PAS_SPAN_ALIGN_LENGTH, QCOM_PAS_CLEAN_BARRIER, 0x10000u, false};

/* ADSP, PAS 1 (Batch B): contiguous DMA metadata held until the caller releases it, MEM_SETUP of
 * the whole carveout (measured: DaguAdspLoad passes DAGU_ADSP_CARVEOUT_SIZE, not the span), pieces
 * packed at p_paddr - min_paddr, and a clean to PoC over the span. */
extern "C" const QcomPasPolicy kQcomPasAdspPolicy = {
    QCOM_PAS_META_ALLOC_DMA32, QCOM_PAS_MEM_SETUP_ALWAYS_CARVEOUT, QCOM_PAS_PLACE_ALWAYS_RELOC,
    QCOM_PAS_BSS_ZERO_PER_SEGMENT, QCOM_PAS_SPAN_ALIGN_LENGTH, QCOM_PAS_CLEAN_POC, 0u, true};

namespace {

/* types.h already provides AlignUp(). */

inline UINT64 MinU64(UINT64 a, UINT64 b)
{
    return a < b ? a : b;
}

/* One writable region. va == nullptr means "write through the backend's range callbacks". */
struct PasSink {
    const QcomPasMemOps *ops;
    UINT8 *va;
    UINT64 pa;
    UINT64 size;
};

BOOL SinkCovers(const PasSink &sink, UINT64 pa, UINT64 len)
{
    if (!sink.va || pa < sink.pa) {
        return false;
    }
    const UINT64 offset = pa - sink.pa;
    return offset <= sink.size && len <= sink.size - offset;
}

void SinkWrite(const PasSink &sink, UINT64 pa, const UINT8 *src, UINT64 len)
{
    if (len == 0u) {
        return;
    }
    if (SinkCovers(sink, pa, len)) {
        __builtin_memcpy(sink.va + (pa - sink.pa), src, (UINTN)len);
        return;
    }
    if (sink.ops->writeRange) {
        sink.ops->writeRange(sink.ops->context, pa, src, len);
    }
}

void SinkZero(const PasSink &sink, UINT64 pa, UINT64 len)
{
    if (len == 0u) {
        return;
    }
    if (SinkCovers(sink, pa, len)) {
        __builtin_memset(sink.va + (pa - sink.pa), 0, (UINTN)len);
        return;
    }
    if (sink.ops->zeroRange) {
        sink.ops->zeroRange(sink.ops->context, pa, len);
    }
}

/* Monolithic image: bytes [fileOffset, fileOffset + len) of the caller's buffer. */
INT32 CopyFromImage(const QcomPasSource *source, const PasSink &sink, UINT64 pa, UINT64 fileOffset,
                    UINT64 len)
{
    if (len == 0u) {
        return QcomPasOk;
    }
    if (fileOffset > source->imageSize || len > source->imageSize - fileOffset) {
        return QcomPasBadElf;
    }
    SinkWrite(sink, pa, source->imageData + fileOffset, len);
    return QcomPasOk;
}

/* Split image header part (.mdt) at fileOffset. */
INT32 CopyFromMdt(const QcomPasSource *source, const PasSink &sink, UINT64 pa, UINT64 fileOffset,
                  UINT64 len)
{
    UINT64 done = 0u;

    if (len == 0u) {
        return QcomPasOk;
    }
    if (!source->read) {
        return QcomPasBadElf;
    }
    if (SinkCovers(sink, pa, len)) {
        return source->read(source->readContext, fileOffset, sink.va + (pa - sink.pa),
                            (BYTES)len) == 0
                   ? QcomPasOk
                   : QcomPasBadElf;
    }
    while (done < len) {
        const UINT64 take = MinU64(len - done, (UINT64)QCOM_PAS_CHUNK_BYTES);
        if (source->read(source->readContext, fileOffset + done, g_pasChunk, (BYTES)take) != 0) {
            return QcomPasBadElf;
        }
        SinkWrite(sink, pa + done, g_pasChunk, take);
        done += take;
    }
    return QcomPasOk;
}

/* One piece of the split firmware (venus.bNN / adsp.bNN) through the caller's copySegment. */
INT32 CopyFromProvider(const QcomPasSource *source, const PasSink &sink, UINT64 pa, UINT32 index,
                       UINT64 pieceOffset, UINT64 len)
{
    UINT64 done = 0u;

    if (len == 0u) {
        return QcomPasOk;
    }
    if (!source->copySegment) {
        return QcomPasSegmentMissing;
    }
    if (SinkCovers(sink, pa, len)) {
        return source->copySegment(source->segmentContext, index, pieceOffset,
                                   sink.va + (pa - sink.pa), len) == 0
                   ? QcomPasOk
                   : QcomPasSegmentMissing;
    }
    while (done < len) {
        const UINT64 take = MinU64(len - done, (UINT64)QCOM_PAS_CHUNK_BYTES);
        if (source->copySegment(source->segmentContext, index, pieceOffset + done, g_pasChunk,
                                take) != 0) {
            return QcomPasSegmentMissing;
        }
        SinkWrite(sink, pa + done, g_pasChunk, take);
        done += take;
    }
    return QcomPasOk;
}

/* The arginfo the three verified call sites use (Iris2Pas kArgInfo* / qcom_scm-64.c). */
UINT32 ArgInfoFor(UINT32 cmd)
{
    switch (cmd) {
    case QCOM_SCM_PAS_INIT_IMAGE:
        return QcomScmArgs(2u, QCOM_SCM_VAL, QCOM_SCM_RW, 0u); /* 0x82 */
    case QCOM_SCM_PAS_MEM_SETUP:
        return QcomScmArgs(3u, QCOM_SCM_VAL, QCOM_SCM_VAL, QCOM_SCM_VAL); /* 0x03 */
    default:
        return QcomScmArgs(1u, QCOM_SCM_VAL, 0u, 0u); /* 0x01 */
    }
}

/* Records one step in the result and returns 0 / QCOM_PAS_INTERNAL_SCM. A caller-supplied
 * QcomPasScmFn has already folded x0 and x1 into its return value (Media/Video's ScmOps
 * contract), so only its rc is available; the QcomScm default path reports both. */
INT32 RecordStep(const QcomPasRequest *request, QcomPasResult *result, UINT32 step, UINT32 cmd,
                 const UINT64 *args, UINT32 nargs)
{
    result->scmRc[step] = 0;
    result->scmStatus[step] = 0;
    result->scmValue[step] = 0u;
    result->scmResumes[step] = 0u;

    if (request->scm) {
        UINT64 ret0 = 0u;
        const INT32 rc = request->scm(request->scmContext, cmd, ArgInfoFor(cmd), args, nargs, &ret0);
        result->scmRc[step] = rc;
        result->scmValue[step] = ret0;
        return rc == 0 ? QcomPasOk : QCOM_PAS_INTERNAL_SCM;
    }

    {
        QcomScmResult scm = {0, 0u, 0u, 0u};
        INT32 rc;
        switch (cmd) {
        case QCOM_SCM_PAS_INIT_IMAGE:
            rc = qcomScmPasInitImage(request->pasId, args[1], &scm);
            break;
        case QCOM_SCM_PAS_MEM_SETUP:
            rc = qcomScmPasMemSetup(request->pasId, args[1], args[2], &scm);
            break;
        case QCOM_SCM_PAS_AUTH_RESET:
            rc = qcomScmPasAuthAndReset(request->pasId, &scm);
            break;
        default:
            rc = qcomScmPasShutdown(request->pasId, &scm);
            break;
        }
        result->scmRc[step] = rc;
        result->scmStatus[step] = scm.status;
        result->scmValue[step] = scm.value;
        result->scmResumes[step] = scm.resumes;
        return rc == 0 ? QcomPasOk : QCOM_PAS_INTERNAL_SCM;
    }
}

} /* namespace */

extern "C" INT32 qcomPasLoad(const QcomPasRequest *request, const QcomPasMemOps *ops,
                             QcomPasResult *result)
{
    const QcomMdtImage *image;
    const QcomPasPolicy *policy;
    const QcomPasSource *source;
    QcomPasResult local;
    QcomPasResult *out;
    PasSink carveout = {nullptr, nullptr, 0u, 0u};
    PasSink metaSink = {nullptr, nullptr, 0u, 0u};
    UINT64 carveoutEnd;
    UINT64 usableEnd;
    UINT64 placementBase;
    UINT64 span;
    UINT64 metaPa = 0u;
    UINT64 metaCapacity = 0u;
    UINT64 metaNeeded;
    UINT64 loaded = 0u;
    UINT32 hashIndex;
    UINT32 pieces = 0u;
    BOOL relocatable;
    BOOL mapped = false;
    BOOL metaAllocated = false;
    INT32 rc;

    if (!request) {
        return QcomPasBadArgument;
    }
    out = result ? result : &local;
    for (UINT32 step = 0u; step < QCOM_PAS_SCM_STEPS; ++step) {
        out->scmRc[step] = QCOM_PAS_STEP_UNUSED;
        out->scmStatus[step] = 0;
        out->scmValue[step] = 0u;
        out->scmResumes[step] = 0u;
    }
    out->segments = 0u;
    out->maps = 0u;
    out->metaPolicy = 0u;
    out->relocatable = 0u;
    out->loadedBytes = 0u;
    out->imagePa = 0u;
    out->imageSpan = 0u;
    out->metaPa = 0u;
    out->metaBytes = 0u;
    out->status = QcomPasBadArgument;

    image = request->image;
    policy = request->policy;
    source = request->source;
    if (!image || !policy || !source || !ops) {
        return QcomPasBadArgument;
    }
    if (request->carveoutPa == 0u || request->carveoutSize == 0u) {
        return QcomPasBadArgument;
    }
    carveoutEnd = request->carveoutPa + request->carveoutSize;
    if (carveoutEnd < request->carveoutPa) {
        return QcomPasBadArgument;
    }
    if (image->count == 0u) {
        out->status = QcomPasNoFirmware;
        return QcomPasNoFirmware;
    }
    if (image->hash_index == QCOM_MDT_NO_HASH || image->hash_size == 0u) {
        out->status = QcomPasNoHashSegment;
        return QcomPasNoHashSegment;
    }
    if (!source->imageData && (!source->read || !source->copySegment)) {
        out->status = QcomPasBadArgument;
        return QcomPasBadArgument;
    }
    if (source->imageData && source->imageSize < (UINT64)image->header_size) {
        out->status = QcomPasBadElf;
        return QcomPasBadElf;
    }
    hashIndex = image->hash_index;
    metaNeeded = AlignUp((UINT64)image->header_size + (UINT64)image->hash_size, QCOM_MDT_PAGE);

    /* ---- placement (step 2) ---------------------------------------------------------------- */
    relocatable = image->relocatable ? true : false;
    placementBase = image->min_paddr;
    switch (policy->placePolicy) {
    case QCOM_PAS_PLACE_RELOC_OR_ABS:
        if (!relocatable) {
            placementBase = request->carveoutPa; /* fixed image: p_paddr is the destination */
        }
        break;
    case QCOM_PAS_PLACE_ALWAYS_RELOC:
        relocatable = true;
        break;
    default:
        /* Pre-linked image (every p_paddr already inside the carveout) keeps its addresses;
         * anything else is packed at the region base and needs PAS_MEM_SETUP. Iris2Pas's rule. */
        if (image->min_paddr >= request->carveoutPa && image->max_end <= carveoutEnd &&
            image->max_end > image->min_paddr) {
            placementBase = request->carveoutPa;
        } else {
            relocatable = true;
        }
        break;
    }
    if (policy->spanAlign == QCOM_PAS_SPAN_ALIGN_END) {
        span = image->max_end <= placementBase
                   ? 0u
                   : AlignUp(image->max_end, QCOM_MDT_PAGE) - placementBase;
    } else {
        span = image->max_end <= placementBase
                   ? 0u
                   : AlignUp(image->max_end - placementBase, QCOM_MDT_PAGE);
    }
    if (span == 0u || span > request->carveoutSize) {
        out->status = QcomPasOutOfRange;
        return QcomPasOutOfRange;
    }
    out->imageSpan = span;
    out->imagePa = request->carveoutPa;
    out->relocatable = relocatable ? 1u : 0u;

    /* ---- metadata placement ---------------------------------------------------------------- */
    usableEnd = carveoutEnd;
    switch (policy->metaPolicy) {
    case QCOM_PAS_META_CARVEOUT_TAIL:
        if (policy->tailMetaBytes == 0u ||
            request->carveoutSize < 2u * policy->tailMetaBytes) {
            out->status = QcomPasBadArgument;
            return QcomPasBadArgument;
        }
        metaCapacity = policy->tailMetaBytes;
        metaPa = carveoutEnd - policy->tailMetaBytes;
        usableEnd = metaPa; /* the image must end below the reserve */
        break;
    case QCOM_PAS_META_CALLER_BUF:
        if (request->metaPa == 0u || request->metaBytes == 0u ||
            request->metaPa + request->metaBytes < request->metaPa) {
            out->status = QcomPasBadArgument;
            return QcomPasBadArgument;
        }
        metaCapacity = request->metaBytes;
        metaPa = request->metaPa;
        if (metaPa >= request->carveoutPa && metaPa < carveoutEnd) {
            usableEnd = metaPa;
        }
        break;
    default:
        if (!ops->allocMeta) {
            out->status = QcomPasNoMemory;
            return QcomPasNoMemory;
        }
        metaCapacity = metaNeeded;
        break;
    }
    if (metaNeeded > metaCapacity) {
        out->status = QcomPasMetaTooLarge;
        return QcomPasMetaTooLarge;
    }
    if (policy->metaPolicy == QCOM_PAS_META_CALLER_BUF && metaPa >= request->carveoutPa &&
        metaPa < carveoutEnd && metaPa + metaNeeded > carveoutEnd) {
        out->status = QcomPasMetaTooLarge;
        return QcomPasMetaTooLarge;
    }

    /* ---- range check every loadable piece before writing anything (step 2, continued) ------- */
    for (UINT32 index = 0u; index < image->count; ++index) {
        const QcomMdtSegment *piece = &image->segment[index];
        UINT64 destination;

        if (!piece->loadable) {
            continue;
        }
        if (piece->address < placementBase) {
            out->status = QcomPasOutOfRange;
            return QcomPasOutOfRange;
        }
        destination = request->carveoutPa + (piece->address - placementBase);
        if (destination < request->carveoutPa ||
            destination + piece->memory_size < destination ||
            destination + piece->memory_size > usableEnd) {
            out->status = QcomPasOutOfRange;
            return QcomPasOutOfRange;
        }
        if (source->imageData &&
            (piece->file_offset > source->imageSize ||
             piece->file_size > source->imageSize - piece->file_offset)) {
            out->status = QcomPasBadElf;
            return QcomPasBadElf;
        }
    }

    /* ---- map the carveout once (step 3) ---------------------------------------------------- */
    carveout.ops = ops;
    carveout.pa = request->carveoutPa;
    carveout.size = request->carveoutSize;
    if (ops->mapCarveout) {
        void *va = ops->mapCarveout(ops->context, request->carveoutPa, request->carveoutSize);
        if (va) {
#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
            /* A kernel mapping of a page-aligned carveout is always page-aligned. Rejecting a
             * misaligned pointer prevents writing into an IOMemoryMap* heap object by mistake. */
            if (((request->carveoutPa & (QCOM_MDT_PAGE - 1u)) == 0u) &&
                ((reinterpret_cast<UINTPTR>(va) & (QCOM_MDT_PAGE - 1u)) != 0u)) {
                if (ops->unmapCarveout) {
                    ops->unmapCarveout(ops->context, va);
                }
                out->status = QcomPasNoMemory;
                return QcomPasNoMemory;
            }
#endif
            mapped = true;
            carveout.va = (UINT8 *)va;
            out->maps = 1u;
        }
    }
    if (!mapped && (!ops->writeRange || !ops->zeroRange)) {
        out->status = QcomPasNoMemory;
        return QcomPasNoMemory; /* no way to reach the carveout at all */
    }
    metaSink = carveout;
    if (policy->metaPolicy == QCOM_PAS_META_ALLOC_DMA32) {
        UINT64 pa = 0u;
        void *va = nullptr;
        if (ops->allocMeta(ops->context, metaNeeded, &pa, &va) != 0 || pa == 0u) {
            if (mapped) {
                ops->unmapCarveout(ops->context, carveout.va);
            }
            out->status = QcomPasNoMemory;
            return QcomPasNoMemory;
        }
        metaPa = pa;
        metaCapacity = metaNeeded;
        metaAllocated = true;
        metaSink.ops = ops;
        metaSink.va = (UINT8 *)va;
        metaSink.pa = pa;
        metaSink.size = metaNeeded;
        out->metaPolicy = (UINT32)QCOM_PAS_META_ALLOC_DMA32;
    } else {
        out->metaPolicy = (UINT32)policy->metaPolicy;
    }
    out->metaPa = metaPa;
    out->metaBytes = metaNeeded;

    /* ---- metadata blob (step 4) ------------------------------------------------------------ */
    SinkZero(metaSink, metaPa, metaNeeded);
    if (source->imageData) {
        rc = CopyFromImage(source, metaSink, metaPa, 0u, (UINT64)image->header_size);
        if (rc == QcomPasOk) {
            rc = CopyFromImage(source, metaSink, metaPa + (UINT64)image->header_size,
                               image->segment[hashIndex].file_offset, (UINT64)image->hash_size);
        }
    } else {
        rc = CopyFromMdt(source, metaSink, metaPa, 0u, (UINT64)image->header_size);
        if (rc == QcomPasOk) {
            if (image->segment[hashIndex].file_offset == (UINT64)image->header_size) {
                /* Hash inlined in the .mdt, right behind the header part (qcom_mdt_load). */
                rc = CopyFromMdt(source, metaSink, metaPa + (UINT64)image->header_size,
                                 (UINT64)image->header_size, (UINT64)image->hash_size);
            } else {
                rc = CopyFromProvider(source, metaSink, metaPa + (UINT64)image->header_size,
                                      hashIndex, 0u, (UINT64)image->hash_size);
            }
        }
    }
    if (rc != QcomPasOk) {
        if (mapped) {
            ops->unmapCarveout(ops->context, carveout.va);
        }
        if (metaAllocated && ops->freeMeta) {
            ops->freeMeta(ops->context, metaSink.va, metaPa, metaNeeded);
        }
        out->status = rc == QcomPasSegmentMissing ? QcomPasSegmentMissing : QcomPasBadElf;
        return out->status;
    }
    if (ops->cleanDcache) {
        ops->cleanDcache(ops->context, metaSink.va, metaPa, metaNeeded);
    }

    /* ---- PAS_INIT_IMAGE (step 5) ----------------------------------------------------------- */
    {
        const UINT64 args[2] = {(UINT64)request->pasId, metaPa};
        if (RecordStep(request, out, QCOM_PAS_SCM_INIT_IMAGE, QCOM_SCM_PAS_INIT_IMAGE, args, 2u) !=
            QcomPasOk) {
            if (mapped) {
                ops->unmapCarveout(ops->context, carveout.va);
            }
            if (metaAllocated && !policy->retainMeta && ops->freeMeta) {
                ops->freeMeta(ops->context, metaSink.va, metaPa, metaNeeded);
            }
            out->status = QcomPasScmInitImage;
            return QcomPasScmInitImage;
        }
    }

    /* ---- PAS_MEM_SETUP (step 6) ------------------------------------------------------------ */
    {
        BOOL call = false;
        UINT64 length = span;

        switch (policy->memSetupPolicy) {
        case QCOM_PAS_MEM_SETUP_IF_RELOC:
            call = relocatable;
            break;
        case QCOM_PAS_MEM_SETUP_ALWAYS_SPAN:
            call = true;
            break;
        default:
            call = true;
            length = request->carveoutSize;
            break;
        }
        if (call) {
            const UINT64 args[3] = {(UINT64)request->pasId, request->carveoutPa, length};
            if (RecordStep(request, out, QCOM_PAS_SCM_MEM_SETUP, QCOM_SCM_PAS_MEM_SETUP, args, 3u) !=
                QcomPasOk) {
                if (mapped) {
                    ops->unmapCarveout(ops->context, carveout.va);
                }
                if (metaAllocated && !policy->retainMeta && ops->freeMeta) {
                    ops->freeMeta(ops->context, metaSink.va, metaPa, metaNeeded);
                }
                out->status = QcomPasScmMemSetup;
                return QcomPasScmMemSetup;
            }
        }
    }

    /* ---- the pieces (step 7) --------------------------------------------------------------- */
    if (policy->bssPolicy == QCOM_PAS_BSS_ZERO_WHOLE_SPAN) {
        SinkZero(carveout, request->carveoutPa, span);
    }
    for (UINT32 index = 0u; index < image->count; ++index) {
        const QcomMdtSegment *piece = &image->segment[index];
        const UINT64 destination =
            request->carveoutPa + (piece->address - placementBase);

        if (!piece->loadable) {
            continue;
        }
        if (policy->bssPolicy != QCOM_PAS_BSS_ZERO_WHOLE_SPAN) {
            SinkZero(carveout, destination, piece->memory_size);
        }
        if (piece->file_size != 0u) {
            rc = source->imageData
                     ? CopyFromImage(source, carveout, destination, piece->file_offset,
                                     piece->file_size)
                     : CopyFromProvider(source, carveout, destination, index, 0u,
                                        piece->file_size);
            if (rc != QcomPasOk) {
                if (mapped) {
                    ops->unmapCarveout(ops->context, carveout.va);
                }
                if (metaAllocated && !policy->retainMeta && ops->freeMeta) {
                    ops->freeMeta(ops->context, metaSink.va, metaPa, metaNeeded);
                }
                out->status = rc == QcomPasSegmentMissing ? QcomPasSegmentMissing
                                                          : QcomPasBadElf;
                return out->status;
            }
        }
        loaded += piece->memory_size;
        ++pieces;
    }
    out->segments = pieces;
    out->loadedBytes = loaded;

    /* ---- flush, then release the mapping before TrustZone owns the region (step 8/9) ------- */
    if (policy->cleanPolicy == QCOM_PAS_CLEAN_POC && ops->cleanDcache) {
        ops->cleanDcache(ops->context, carveout.va, request->carveoutPa, span);
    }
    if (ops->barrier) {
        ops->barrier(ops->context);
    }
    if (mapped) {
        ops->unmapCarveout(ops->context, carveout.va);
        mapped = false;
        carveout.va = nullptr;
    }

    /* ---- PAS_AUTH_AND_RESET (step 10) ------------------------------------------------------ */
    {
        const UINT64 args[1] = {(UINT64)request->pasId};
        if (RecordStep(request, out, QCOM_PAS_SCM_AUTH, QCOM_SCM_PAS_AUTH_RESET, args, 1u) !=
            QcomPasOk) {
            if (metaAllocated && !policy->retainMeta && ops->freeMeta) {
                ops->freeMeta(ops->context, metaSink.va, metaPa, metaNeeded);
            }
            out->status = QcomPasScmAuthAndReset;
            return QcomPasScmAuthAndReset;
        }
    }

    if (metaAllocated && !policy->retainMeta && ops->freeMeta) {
        ops->freeMeta(ops->context, metaSink.va, metaPa, metaNeeded);
    }
    out->status = QcomPasOk;
    return QcomPasOk;
}

extern "C" INT32 qcomPasShutdown(UINT32 pasId, QcomPasScmFn scm, void *scmContext)
{
    const UINT64 args[1] = {(UINT64)pasId};

    if (!scm) {
        return qcomScmPasShutdown(pasId, nullptr) == 0 ? QcomPasOk : QcomPasScmShutdown;
    }
    return scm(scmContext, QCOM_SCM_PAS_SHUTDOWN, ArgInfoFor(QCOM_SCM_PAS_SHUTDOWN), args, 1u,
               nullptr) == 0
               ? QcomPasOk
               : QcomPasScmShutdown;
}

extern "C" const char *qcomPasStatusName(INT32 status)
{
    switch (status) {
    case QcomPasOk:
        return "ok";
    case QcomPasBadArgument:
        return "bad argument";
    case QcomPasNotInitialised:
        return "not initialised";
    case QcomPasNoFirmware:
        return "no firmware image";
    case QcomPasBadElf:
        return "bad ELF / short image";
    case QcomPasNoHashSegment:
        return "no hash segment";
    case QcomPasSegmentMissing:
        return "segment data missing";
    case QcomPasOutOfRange:
        return "segment outside carveout";
    case QcomPasMetaTooLarge:
        return "metadata does not fit";
    case QcomPasScmInitImage:
        return "PAS_INIT_IMAGE failed";
    case QcomPasScmMemSetup:
        return "PAS_MEM_SETUP failed";
    case QcomPasScmAuthAndReset:
        return "PAS_AUTH_AND_RESET failed";
    case QcomPasScmShutdown:
        return "PAS_SHUTDOWN failed";
    case QcomPasNotBooted:
        return "not booted";
    case QcomPasNoMemory:
        return "no carveout access / metadata allocation failed";
    case QcomPasIoError:
        return "I/O error";
    default:
        return "unknown";
    }
}

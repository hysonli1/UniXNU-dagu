// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2Pas.cpp - PAS 9 (venus) boot for the video core, on top of package/_Qcom/scm.
 *
 * This file is the IRIS2 consumer of the shared base:
 *   QcomMdt   parses venus.mdt / venus.mbn (ELF32 or ELF64) into program headers,
 *   QcomPas   runs the fixed PAS sequence with kQcomPasVenusPolicy,
 *   QcomScm   (kernel backend only) issues the single SMC instruction, the 30 ms EBUSY backoff,
 * and the injected ScmOps below are the backend QcomPas writes through. There is no SMC glue,
 * no ELF parser and no per-segment map/unmap left in this file - only the video policy and the
 * adapter between the class's public contract and QcomPas.
 *
 * Behaviour that must not move (M5.1 hardware decode + encode are proven on it):
 *   - metadata: caller buffer if one was set, else (kernel) a contiguous DMA buffer outside the
 *     5 MiB carveout, else 64 KiB at the carveout tail with the image required to end below it;
 *   - a pre-linked image (p_paddr already inside the carveout) is copied to its own addresses
 *     and skips PAS_MEM_SETUP; anything else is packed at the region base and reports
 *     PAS_MEM_SETUP(pas, carveout, align_up(span, 4 KiB));
 *   - PAS_INIT_IMAGE -> PAS_MEM_SETUP -> copy -> PAS_AUTH_AND_RESET, and the carveout is never
 *     mapped when auth runs.
 */
#include "Iris2Pas.h"

#include "soc/Qcom/scm/QcomPas.h"
#include "soc/Qcom/scm/QcomScm.h"


#ifndef DAGU_VIDEO_HOST_TEST
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#endif

namespace dagu_video {
namespace {

const char *FwBaseName(const char *path)
{
    const char *base = path;
    for (const char *p = path; p && *p; ++p) {
        if (*p == '/') {
            base = p + 1;
        }
    }
    return base;
}

bool FwEndsWith(const char *name, const char *suffix)
{
    if (!name || !suffix) {
        return false;
    }
    UINT32 n = 0;
    UINT32 s = 0;
    while (name[n]) {
        ++n;
    }
    while (suffix[s]) {
        ++s;
    }
    if (s > n) {
        return false;
    }
    for (UINT32 i = 0; i < s; ++i) {
        if (name[n - s + i] != suffix[i]) {
            return false;
        }
    }
    return true;
}

bool FwEquals(const char *a, const char *b)
{
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        if (*a != *b) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == *b;
}

/* ---------------------------------------------------------------------------------------------
 * QcomPas memory backend for this consumer.
 *
 * The kernel build maps the whole carveout once (write-combine) and copies through it; the host
 * build has no physical memory, so range callbacks are the only backend and the injected ScmOps
 * see every write - which is exactly what its tests assert.
 * ------------------------------------------------------------------------------------------- */
struct RangeCtx {
    const Iris2Pas::ScmOps *ops;
#ifndef DAGU_VIDEO_HOST_TEST
    IOMemoryMap *carveout_map;
#endif
};

void IrisWriteRange(void *context, UINT64 pa, const UINT8 *src, UINT64 len)
{
    const RangeCtx *range = static_cast<const RangeCtx *>(context);
    if (range && range->ops->copy_to_phys && len != 0u) {
        range->ops->copy_to_phys(range->ops->ctx, pa, src, (UINT32)len);
    }
}

void IrisZeroRange(void *context, UINT64 pa, UINT64 len)
{
    const RangeCtx *range = static_cast<const RangeCtx *>(context);
    if (range && range->ops->zero_phys && len != 0u) {
        range->ops->zero_phys(range->ops->ctx, pa, (UINT32)len);
    }
}

/* The alias is chosen by physical address: a cached DMA metadata buffer must be cleaned through
 * its own VA (dc civac), while the carveout is written through a write-combined mapping and only
 * a dsb is needed. */
void IrisClean(void *context, const void *va, UINT64 pa, UINT64 len)
{
    const RangeCtx *range = static_cast<const RangeCtx *>(context);
    (void)va;
    if (range && range->ops->cache_clean && len != 0u) {
        range->ops->cache_clean(range->ops->ctx, pa, (UINT32)len);
    }
}

#ifndef DAGU_VIDEO_HOST_TEST
/* ---------------------------------------------------------------------------------------------
 * Kernel backend: one carveout mapping (kIOMapWriteCombineCache, like the GPU ZAP region and the
 * ADSP carveout) and a physically contiguous metadata buffer.
 * ------------------------------------------------------------------------------------------- */
IOBufferMemoryDescriptor *g_pas_meta_desc = nullptr;
UINT8 *g_pas_meta_va = nullptr;
UINT64 g_pas_meta_pa = 0;
UINT32 g_pas_meta_size = 0;

UINT8 *PasMetaAlias(UINT64 pa, UINT32 len)
{
    if (!g_pas_meta_va || g_pas_meta_pa == 0u || len == 0u) {
        return nullptr;
    }
    if (pa >= g_pas_meta_pa && pa + len <= g_pas_meta_pa + g_pas_meta_size) {
        return g_pas_meta_va + (pa - g_pas_meta_pa);
    }
    return nullptr;
}

void PasCleanVaToPoc(const void *va, UINT32 len)
{
    UINT64 ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const UINTPTR line = static_cast<UINTPTR>(4u) << ((ctr >> 16) & 15u);
    const UINTPTR start = reinterpret_cast<UINTPTR>(va) & ~(line - 1u);
    const UINTPTR stop = reinterpret_cast<UINTPTR>(va) + len;
    for (UINTPTR a = start; a < stop; a += line) {
        __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void *IrisMapCarveout(void *context, UINT64 pa, UINT64 size)
{
    auto *range = static_cast<RangeCtx *>(context);
    if (!range || pa == 0u || size == 0u) {
        return nullptr;
    }
    if (range->carveout_map) {
        range->carveout_map->release();
        range->carveout_map = nullptr;
    }
    IODeviceMemory *memory = IODeviceMemory::withRange(pa, size);
    if (!memory) {
        return nullptr;
    }
    IOMemoryMap *map = memory->map(kIOMapAnywhere | kIOMapWriteCombineCache);
    memory->release();
    if (!map) {
        return nullptr;
    }
    void *va = reinterpret_cast<void *>(map->getVirtualAddress());
    if (!va) {
        map->release();
        return nullptr;
    }
    range->carveout_map = map; /* +1 retained; IrisUnmapCarveout releases it */
    return va;
}

void IrisUnmapCarveout(void *context, void *)
{
    auto *range = static_cast<RangeCtx *>(context);
    if (range && range->carveout_map) {
        range->carveout_map->release();
        range->carveout_map = nullptr;
    }
}

bool PasEnsureKernelMetaBuf(UINT64 size, UINT64 *out_pa, void **out_va)
{
    if (g_pas_meta_desc && g_pas_meta_va && g_pas_meta_pa != 0u && g_pas_meta_size >= size) {
        *out_pa = g_pas_meta_pa;
        *out_va = g_pas_meta_va;
        return true;
    }
    if (g_pas_meta_desc) {
        g_pas_meta_desc->complete();
        g_pas_meta_desc->release();
        g_pas_meta_desc = nullptr;
        g_pas_meta_va = nullptr;
        g_pas_meta_pa = 0;
        g_pas_meta_size = 0;
    }
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        (IOByteCount)size, 0x000000FFFFFFF000ULL);
    if (!desc) {
        return false;
    }
    if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        desc->release();
        return false;
    }
    auto *va = static_cast<UINT8 *>(desc->getBytesNoCopy());
    const UINT64 pa = static_cast<UINT64>(desc->getPhysicalSegment(0, nullptr));
    if (!va || pa == 0u) {
        desc->complete();
        desc->release();
        return false;
    }
    g_pas_meta_desc = desc;
    g_pas_meta_va = va;
    g_pas_meta_pa = pa;
    g_pas_meta_size = (UINT32)size;
    *out_pa = pa;
    *out_va = va;
    return true;
}

void PasReleaseKernelMetaBuf()
{
    if (g_pas_meta_desc) {
        g_pas_meta_desc->complete();
        g_pas_meta_desc->release();
        g_pas_meta_desc = nullptr;
        g_pas_meta_va = nullptr;
        g_pas_meta_pa = 0;
        g_pas_meta_size = 0;
    }
}

INT32 IrisAllocMeta(void *, UINT64 bytes, UINT64 *pa_out, void **va_out)
{
    UINT64 pa = 0u;
    void *va = nullptr;
    if (!PasEnsureKernelMetaBuf(bytes, &pa, &va)) {
        return -1;
    }
    *pa_out = pa;
    *va_out = va;
    return 0;
}

void IrisFreeMeta(void *, void *, UINT64, UINT64)
{
    PasReleaseKernelMetaBuf();
}

void IrisBarrier(void *)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

/* SIP SMC through the shared transport: QcomScm issues the single SMC instruction inside the
 * global lock, continues an INTERRUPTED call and backs off 30 ms x 20 on V2_EBUSY. The one line
 * of diagnostics the old private copy printed is kept. */
int PasKernelScmCall(void *, UINT32 svc, UINT32 cmd, UINT32 arginfo, const UINT64 *args,
                     UINT32 nargs, UINT64 *ret0)
{
    QcomScmResult result;
    const INT32 rc = qcomScmCall(svc, cmd, arginfo, args, nargs, &result);
    IOLog("DAGU-VIDEO: scm cmd=0x%x arginfo=0x%x nargs=%u -> a0=%lld a1=0x%llx resumes=%u\n",
          (unsigned)cmd, (unsigned)arginfo, (unsigned)nargs, (long long)result.status,
          (unsigned long long)result.value, (unsigned)result.resumes);
    if (ret0) {
        *ret0 = result.value;
    }
    if (rc != 0 || result.status != 0 || result.value != 0u) {
        return -1;
    }
    return 0;
}

void PasKernelCopyToPhys(void *, UINT64 pa, const UINT8 *src, UINT32 len)
{
    if (!src || len == 0u) {
        return;
    }
    /* A cached XNU metadata buffer is written through its own VA, so the following dc civac
     * flushes the bytes instead of evicting stale lines over a write-combined write. The
     * carveout never reaches this callback (it is mapped), which keeps the hot path a memcpy. */
    if (UINT8 *alias = PasMetaAlias(pa, len)) {
        for (UINT32 i = 0; i < len; ++i) {
            alias[i] = src[i];
        }
        return;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void PasKernelZeroPhys(void *, UINT64 pa, UINT32 len)
{
    if (len == 0u) {
        return;
    }
    if (UINT8 *alias = PasMetaAlias(pa, len)) {
        for (UINT32 i = 0; i < len; ++i) {
            alias[i] = 0;
        }
        return;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void PasKernelCacheClean(void *, UINT64 pa, UINT32 len)
{
    if (len == 0u) {
        return;
    }
    if (UINT8 *alias = PasMetaAlias(pa, len)) {
        PasCleanVaToPoc(alias, len);
        return;
    }
    /* Carveout bytes are written through a write-combined mapping and flushed by dsb (the same
     * rule A650Zap.cpp and the ADSP loader follow). */
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif  // !DAGU_VIDEO_HOST_TEST

}  // namespace

bool Iris2Pas::Init(const ScmOps *ops)
{
    initialised_ = false;
    booted_ = false;
    ops_ = nullptr;

    if (ops) {
        if (!ops->scm_call || !ops->copy_to_phys || !ops->zero_phys || !ops->cache_clean) {
            return false;
        }
        ops_ = ops;
        initialised_ = true;
        return true;
    }

#ifndef DAGU_VIDEO_HOST_TEST
    /* The kernel table is the shared transport: the SCM pointer is filled in from QcomScm, and
     * the memory hooks keep the metadata-alias special case. */
    static const ScmOps kernelOps = {&PasKernelScmCall, &PasKernelCopyToPhys,
                                     &PasKernelZeroPhys, &PasKernelCacheClean, nullptr};
    ops_ = &kernelOps;
    initialised_ = true;
    return true;
#else
    return false;
#endif
}

void Iris2Pas::SetFirmwareTable(const DaguVideoFwSegment *segs, UINT32 count)
{
    table_ = segs;
    table_count_ = segs ? count : 0u;
}

void Iris2Pas::SetMetadataBuffer(UINT64 pa, UINT32 size)
{
    meta_pa_override_ = pa;
    meta_size_override_ = size;
}

bool Iris2Pas::Valid() const
{
    return initialised_ && ops_ && ops_->scm_call && ops_->copy_to_phys && ops_->zero_phys &&
           ops_->cache_clean;
}

Iris2Pas::TableView Iris2Pas::CurrentTable() const
{
    TableView view = {table_, table_count_};
#ifndef DAGU_VIDEO_HOST_TEST
    if ((!view.segs || view.count == 0) && DAGU_VIDEO_FW_BLOB_HEADER_PRESENT) {
        view.segs = g_dagu_video_fw_segments;
        view.count = g_dagu_video_fw_segment_count;
    }
#endif
    if (!view.segs) {
        view.count = 0;
    }
    return view;
}

bool Iris2Pas::HasFirmware() const
{
    const TableView view = CurrentTable();
    if (!view.segs || view.count == 0) {
        return false;
    }
    for (UINT32 i = 0; i < view.count; ++i) {
        if (view.segs[i].data && view.segs[i].size >= 4u) {
            return true;
        }
    }
    return false;
}

/* "<dir>/<base>.mdt" segment i lives in "<base>.bNN" (qcom_mdt_load: kasprintf "%s.b%02d").
 * Names are matched on the basename because the embedded table may carry paths. */
const DaguVideoFwSegment *Iris2Pas::FindSegmentFile(const TableView &table, const char *mdt_name,
                                                    UINT32 index)
{
    if (!table.segs || !mdt_name || index > 99u) {
        return nullptr;
    }
    const char *base = FwBaseName(mdt_name);
    UINT32 base_len = 0;
    while (base[base_len] && base[base_len] != '.') {
        ++base_len;
    }
    if (base_len == 0u || base_len > 24u) {
        return nullptr;
    }

    char want[32];
    for (UINT32 i = 0; i < base_len; ++i) {
        want[i] = base[i];
    }
    want[base_len + 0] = '.';
    want[base_len + 1] = 'b';
    want[base_len + 2] = char('0' + (index / 10u) % 10u);
    want[base_len + 3] = char('0' + (index % 10u));
    want[base_len + 4] = '\0';

    for (UINT32 i = 0; i < table.count; ++i) {
        const char *name = table.segs[i].name;
        if (name && FwEquals(FwBaseName(name), want)) {
            return &table.segs[i];
        }
    }
    /* Tolerate a table whose header was renamed: accept any ".bNN" entry. */
    char tail[8];
    tail[0] = '.';
    tail[1] = 'b';
    tail[2] = char('0' + (index / 10u) % 10u);
    tail[3] = char('0' + (index % 10u));
    tail[4] = '\0';
    for (UINT32 i = 0; i < table.count; ++i) {
        const char *name = table.segs[i].name;
        if (name && FwEndsWith(FwBaseName(name), tail)) {
            return &table.segs[i];
        }
    }
    return nullptr;
}

/* QcomPasScmFn: forwards to the injected hooks (so the host tests still see every SMC word) and
 * owns the ScmCalls() counter. */
int Iris2Pas::ScmThunk(void *context, UINT32 cmd, UINT32 arginfo, const UINT64 *args,
                       UINT32 nargs, UINT64 *ret0)
{
    Thunk *thunk = static_cast<Thunk *>(context);
    ++thunk->self->scm_calls_;
    return thunk->ops->scm_call(thunk->ops->ctx, kScmServiceSip, cmd, arginfo, args, nargs, ret0);
}

namespace {

/* The .mdt / .mbn bytes of the image the loader asked for, so QcomPas can read the header part
 * out of it (a split .mdt) or copy pieces straight out of it (a single .mbn). */
struct ImageView {
    const UINT8 *data;
    UINT32 size;
};

INT32 ImageRead(void *context, UINT64 offset, void *to, BYTES length)
{
    const ImageView *view = static_cast<const ImageView *>(context);
    if (!view || !view->data || !to || offset > view->size ||
        (UINT64)length > (UINT64)view->size - offset) {
        return -1;
    }
    UINT8 *bytes = static_cast<UINT8 *>(to);
    for (UINT64 i = 0; i < (UINT64)length; ++i) {
        bytes[i] = view->data[offset + i];
    }
    return 0;
}

/* A split image's pieces come from the firmware table ("<base>.bNN"), which is what the video
 * blob carries and what request_firmware_into_buf would read on the device. */
struct PieceView {
    Iris2Pas::TableView table;
    const char *mdt_name;
};

INT32 PieceRead(void *context, UINT32 index, UINT64 offset, UINT8 *dst, UINT64 len)
{
    const PieceView *view = static_cast<const PieceView *>(context);
    const DaguVideoFwSegment *segment = Iris2Pas::FindSegmentFile(view->table, view->mdt_name, index);
    if (!segment || !segment->data || !dst) {
        return -1;
    }
    if (offset > segment->size || len > (UINT64)segment->size - offset) {
        return -1;
    }
    for (UINT64 i = 0; i < len; ++i) {
        dst[i] = segment->data[offset + i];
    }
    return 0;
}

}  // namespace

int Iris2Pas::LoadAndBoot(UINT64 carveout_pa, UINT32 carveout_size, UINT32 *out_loaded_bytes)
{
    loaded_bytes_ = 0;
    image_pa_ = 0;
    image_span_ = 0;
    meta_bytes_ = 0;
    split_mdt_ = false;
    booted_ = false;
    if (out_loaded_bytes) {
        *out_loaded_bytes = 0;
    }
    if (!Valid()) {
        return kErrNotInitialised;
    }
    if (carveout_pa == 0u || carveout_size < (2u * kMetaReserve)) {
        return kErrArgument;
    }

    const TableView table = CurrentTable();
    if (!table.segs || table.count == 0u) {
        return kErrNoFirmware;
    }

    /* 1. Header blob: the split image's .mdt, else a single .mbn, else the only entry. */
    const DaguVideoFwSegment *hdr = nullptr;
    bool split = false;
    for (UINT32 i = 0; i < table.count && !hdr; ++i) {
        if (table.segs[i].name && FwEndsWith(FwBaseName(table.segs[i].name), ".mdt")) {
            hdr = &table.segs[i];
            split = true;
        }
    }
    if (!hdr) {
        for (UINT32 i = 0; i < table.count && !hdr; ++i) {
            if (table.segs[i].name && FwEndsWith(FwBaseName(table.segs[i].name), ".mbn")) {
                hdr = &table.segs[i];
            }
        }
    }
    if (!hdr) {
        if (table.count != 1u) {
            return kErrNoFirmware;
        }
        hdr = &table.segs[0];
    }
    if (!hdr->data || hdr->size < 52u) {
        return kErrBadElf;
    }
    split_mdt_ = split;

    /* 2. Program headers (ELF32 or ELF64) through the shared parser. */
    QcomMdtImage image;
    const INT32 parse = qcom_mdt_parse_buffer(&image, hdr->data, hdr->size);
    if (parse != QcomMdtOk) {
        return kErrBadElf;
    }
    if (image.hash_index == QCOM_MDT_NO_HASH || image.hash_size == 0u) {
        return kErrNoHashSegment;
    }

    /* 3. Metadata placement: caller buffer, else (kernel) a separate contiguous buffer outside
     * the 5 MiB carveout (the real venus.mdt spans 0x4FF020 = 5116 KiB, leaving only 4 KiB at the
     * carveout tail), else the tail-of-carveout fallback. */
    QcomPasPolicy policy = kQcomPasVenusPolicy;
    UINT64 meta_pa = 0u;
    UINT64 meta_bytes = 0u;
    if (meta_pa_override_ != 0u && meta_size_override_ != 0u) {
        policy.metaPolicy = QCOM_PAS_META_CALLER_BUF;
        meta_pa = meta_pa_override_;
        meta_bytes = meta_size_override_;
    } else {
#ifndef DAGU_VIDEO_HOST_TEST
        if (ops_ != nullptr && ops_->scm_call == &PasKernelScmCall) {
            policy.metaPolicy = QCOM_PAS_META_ALLOC_DMA32;
            policy.retainMeta = true; /* released by Shutdown()/the next boot, not by the loader */
        } else
#endif
        {
            policy.metaPolicy = QCOM_PAS_META_CARVEOUT_TAIL;
        }
    }

    /* 4. Sources: split pieces from the firmware table, a single image straight from its buffer. */
    ImageView image_view = {hdr->data, hdr->size};
    PieceView piece_view = {table, hdr->name};
    QcomPasSource source = {};
    if (split) {
        source.read = &ImageRead;
        source.readContext = &image_view;
        source.copySegment = &PieceRead;
        source.segmentContext = &piece_view;
    } else {
        source.imageData = hdr->data;
        source.imageSize = hdr->size;
    }

    RangeCtx range = {};
    range.ops = ops_;
    QcomPasMemOps mem_ops = {};
    mem_ops.writeRange = &IrisWriteRange;
    mem_ops.zeroRange = &IrisZeroRange;
    mem_ops.cleanDcache = &IrisClean;
    mem_ops.context = &range;
#ifndef DAGU_VIDEO_HOST_TEST
    /* A kernel build reaches the carveout through one write-combine mapping. An injected hook
     * table (a caller's own backend) keeps the range path, so it still sees every write. */
    if (ops_->scm_call == &PasKernelScmCall) {
        mem_ops.mapCarveout = &IrisMapCarveout;
        mem_ops.unmapCarveout = &IrisUnmapCarveout;
        mem_ops.allocMeta = &IrisAllocMeta;
        mem_ops.freeMeta = &IrisFreeMeta;
        mem_ops.barrier = &IrisBarrier;
    }
#endif

    Thunk thunk = {this, ops_};
    QcomPasRequest request = {};
    request.image = &image;
    request.source = &source;
    request.policy = &policy;
    request.pasId = kPasIdVenus;
    request.carveoutPa = carveout_pa;
    request.carveoutSize = carveout_size;
    request.metaPa = meta_pa;
    request.metaBytes = meta_bytes;
    request.scm = &ScmThunk;
    request.scmContext = &thunk;

    QcomPasResult result;
    const INT32 rc = qcomPasLoad(&request, &mem_ops, &result);

    image_pa_ = result.imagePa;
    image_span_ = (UINT32)result.imageSpan;
    meta_bytes_ = (UINT32)result.metaBytes;
    loaded_bytes_ = (UINT32)result.loadedBytes;
    if (rc == QcomPasOk) {
        booted_ = true;
        if (out_loaded_bytes) {
            *out_loaded_bytes = loaded_bytes_;
        }
        return kOk;
    }
    booted_ = false;
    /* QcomPasNoMemory can only mean "the metadata buffer could not be allocated here" (the
     * carveout is always reachable once a source exists). */
    if (rc == QcomPasNoMemory) {
        return kErrMetaTooLarge;
    }
    if (rc == QcomPasIoError) {
        return kErrBadElf;
    }
    return rc;
}

int Iris2Pas::Shutdown()
{
    if (!Valid()) {
        return kErrNotInitialised;
    }
    if (!booted_) {
        return kErrNotBooted;
    }
    Thunk thunk = {this, ops_};
    const int rc = qcomPasShutdown(kPasIdVenus, &ScmThunk, &thunk);
    if (rc != QcomPasOk) {
        return kErrScmShutdown;
    }
    booted_ = false;
#if !defined(DAGU_VIDEO_HOST_TEST)
    if (ops_ != nullptr && ops_->scm_call == &PasKernelScmCall) {
        PasReleaseKernelMetaBuf();
    }
#endif
    return kOk;
}

const char *Iris2Pas::StatusName(int st)
{
    switch (st) {
    case kOk: return "ok";
    case kErrArgument: return "bad argument";
    case kErrNotInitialised: return "not initialised";
    case kErrNoFirmware: return "no firmware table";
    case kErrBadElf: return "bad ELF";
    case kErrNoHashSegment: return "no hash segment";
    case kErrSegmentMissing: return "segment file missing";
    case kErrOutOfRange: return "segment outside carveout";
    case kErrMetaTooLarge: return "metadata too large";
    case kErrScmInitImage: return "PAS_INIT_IMAGE failed";
    case kErrScmMemSetup: return "PAS_MEM_SETUP failed";
    case kErrScmAuthAndReset: return "PAS_AUTH_AND_RESET failed";
    case kErrScmShutdown: return "PAS_SHUTDOWN failed";
    case kErrNotBooted: return "not booted";
    default: return "unknown";
    }
}

}  // namespace dagu_video

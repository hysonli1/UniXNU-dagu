/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 650 ZAP shader loader & TrustZone secure-mode exit.
 *
 * Adapted from SM8250_UniXNU-tb371fc/package/Tb371fcGpu/GpuProbe.cpp lines 851-1004
 * (scmCall, cleanToPoc, zapLoad, leaveSecure) and matched to dagu's stock DT
 * pil_gpu_region@0x8681a000 (+0x2000, no-map).
 *
 * The PAS sequence itself now lives in package/_Qcom/scm - QcomMdt parses the embedded ELF32,
 * QcomPas runs it with kQcomPasZapPolicy, QcomScm issues the single SMC instruction - so this file
 * only the GPU half:
 *   3. SCM PAS 13: PAS_INIT_IMAGE, PAS_MEM_SETUP (relocatable image only), the pieces copied into
 *      pil_gpu_region, the mapping released, PAS_AUTH_AND_RESET.
 *   4. Submit PM4 TYPE7 CP_SET_SECURE_MODE(0x66, payload=0) via GpuCp::SubmitDirect.
 *   5. Fallback if SCM PAS 13 fails: direct write RBBM_SECVID_TRUST_CNTL(0xF400)=0.
 *
 * Kept verbatim from the original: the pil_gpu_region address/size, the XNU-RAM overlap check
 * against vm_first_phys/vm_last_phys, the < 2^40 physically-contiguous metadata descriptor held
 * for the object's lifetime (meta_desc_), and the direct-write fallback. */
#include "A650Zap.h"
#include "A650Pm4.h"
#include "A650Regs.h"
#include "DebugUtil/DebugUtil.h"

/* The shared PAS base. This TU is built by scripts/dagu/dagu-gpu-kernel.py, whose include set is
 * package/Common + the Adreno650 directories; the base is reached relatively so adding it does not
 * change that script (and so the archive stays free of qcom/scm objects: Batch B builds them into
 * libDaguQcom.a, which the kernel force-loads once). */
#include "../../../_Qcom/scm/QcomMdt.h"
#include "../../../_Qcom/scm/QcomPas.h"

#ifdef DAGU_GPU_KERNEL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>

extern "C" {
extern const unsigned char dagu_a650_zap_firmware[];
extern const unsigned long dagu_a650_zap_firmware_bytes;
extern uint64_t vm_first_phys, vm_last_phys;
}
#endif

namespace dagu_gpu {

#ifdef DAGU_GPU_KERNEL
namespace {

constexpr uint32_t kGpuPasId = 13u;           /* DT qcom,kgsl-hyp qcom,pas-id */
constexpr uint64_t kZapPhys = 0x8681a000ull;  /* DT pil_gpu_region@8681a000, no-map */
constexpr uint64_t kZapBytes = 0x2000ull;

/* Metadata: physically contiguous below 2^40, cleaned to PoC, held until this object dies. */
constexpr uint64_t kMetaPhysMask = 0xFFFFFFF000ull;
constexpr uint64_t kMetaLimit = 0x4000ull; /* ehdr + hash must stay under one 16 KiB page run */

void CleanToPoc(const void *p, size_t len)
{
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = static_cast<size_t>(4u) << ((ctr >> 16) & 15u);
    const uintptr_t start = reinterpret_cast<uintptr_t>(p) & ~(line - 1);
    const uintptr_t end = reinterpret_cast<uintptr_t>(p) + len;
    for (uintptr_t a = start; a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

uint32_t MsSince(uint64_t start)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
    return static_cast<uint32_t>(ns / 1000000ull);
}

/* The QcomPas backend for the GPU region: one write-combine mapping of pil_gpu_region and a
 * metadata descriptor in the low-DMA window. */
struct ZapCtx {
    void **metaSlot;
    IOMemoryMap *carveoutMap;
};

void *ZapMapCarveout(void *context, UINT64 pa, UINT64 size)
{
    auto *ctx = static_cast<ZapCtx *>(context);
    if (!ctx || pa == 0u || size == 0u) {
        return nullptr;
    }
    if (ctx->carveoutMap) {
        ctx->carveoutMap->release();
        ctx->carveoutMap = nullptr;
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
    ctx->carveoutMap = map; /* +1 retained; ZapUnmapCarveout releases it */
    return va;
}

void ZapUnmapCarveout(void *context, void *)
{
    auto *ctx = static_cast<ZapCtx *>(context);
    if (ctx && ctx->carveoutMap) {
        ctx->carveoutMap->release();
        ctx->carveoutMap = nullptr;
    }
}

INT32 ZapAllocMeta(void *context, UINT64 bytes, UINT64 *paOut, void **vaOut)
{
    auto *ctx = static_cast<ZapCtx *>(context);
    void **slot = ctx ? ctx->metaSlot : nullptr;
    IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        static_cast<IOByteCount>(bytes), kMetaPhysMask);
    if (!desc || desc->prepare() != kIOReturnSuccess) {
        if (desc) {
            desc->release();
        }
        LOG_ERROR(TAG_GPU, GPU_ZAP, "metadata buffer alloc/prepare failed (bytes=%llu)\n",
                  (unsigned long long)bytes);
        return -1;
    }
    auto *va = static_cast<uint8_t *>(desc->getBytesNoCopy());
    const uint64_t pa = desc->getPhysicalSegment(0, nullptr);
    if (!va || !pa) {
        desc->complete();
        desc->release();
        LOG_ERROR(TAG_GPU, GPU_ZAP, "metadata VA/PA missing\n");
        return -1;
    }
    /* Replace the descriptor from a previous load, exactly as the private copy did. */
    if (slot && *slot) {
        auto *old = static_cast<IOBufferMemoryDescriptor *>(*slot);
        old->complete();
        old->release();
    }
    if (slot) {
        *slot = desc;
    }
    *paOut = pa;
    *vaOut = va;
    return 0;
}

void ZapFreeMeta(void *, void *, UINT64, UINT64)
{
    /* retainMeta: the descriptor is owned by A650Zap and released in its destructor. */
}

void ZapClean(void *, const void *va, UINT64, UINT64 len)
{
    if (va) {
        CleanToPoc(va, static_cast<size_t>(len));
    }
}

void ZapBarrier(void *)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

/* qcom_scm_pas_* for a650_zap.elf (GpuProbe.cpp:904-994). */
bool ZapLoadPil(void **meta_desc_out)
{
    /* The PIL region must not overlap XNU-managed RAM: TrustZone locks it after auth. */
    if (kZapPhys + kZapBytes > vm_first_phys && kZapPhys < vm_last_phys) {
        LOG_ERROR(TAG_GPU, GPU_ZAP,
                  "pil region 0x%llx+0x%llx overlaps XNU RAM [0x%llx..0x%llx]\n",
                  (unsigned long long)kZapPhys, (unsigned long long)kZapBytes,
                  (unsigned long long)vm_first_phys, (unsigned long long)vm_last_phys);
        return false;
    }

    const uint8_t *fw = dagu_a650_zap_firmware;
    const uint64_t size = static_cast<uint64_t>(dagu_a650_zap_firmware_bytes);
    QcomMdtImage image;

    if (!fw || size < QCOM_MDT_EHDR32 || qcom_mdt_parse_buffer(&image, fw, size) != QcomMdtOk ||
        image.elf_class != QCOM_MDT_ELFCLASS32) {
        LOG_ERROR(TAG_GPU, GPU_ZAP, "invalid ELF header (size=%llu)\n", (unsigned long long)size);
        return false;
    }
    if (image.segment[0].type == QCOM_MDT_PT_LOAD) {
        LOG_ERROR(TAG_GPU, GPU_ZAP, "unexpected PT_LOAD at phdr[0]\n");
        return false;
    }

    /* Hash segment, searched from phdr 1 exactly as before. */
    INT32 hashIndex = -1;
    for (UINT32 i = 1; i < image.count && hashIndex < 0; ++i) {
        if (image.segment[i].hash) {
            hashIndex = static_cast<INT32>(i);
        }
    }
    if (hashIndex < 0) {
        LOG_ERROR(TAG_GPU, GPU_ZAP, "hash segment not found in ELF\n");
        return false;
    }

    const uint64_t lo = image.min_paddr;
    const uint64_t hi = AlignUp(image.max_end, static_cast<UINT64>(QCOM_MDT_PAGE));
    if (lo >= hi || (hi - lo) > kZapBytes) {
        LOG_ERROR(TAG_GPU, GPU_ZAP, "loadable span invalid (lo=0x%llx hi=0x%llx max=0x%llx)\n",
                  (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)kZapBytes);
        return false;
    }

    const uint64_t ehdr = image.header_size;
    const uint64_t hashBytes = image.segment[hashIndex].file_size;
    const uint64_t hashOff = image.segment[hashIndex].file_offset;
    if (ehdr > size || hashOff + hashBytes > size || ehdr + hashBytes > kMetaLimit) {
        LOG_ERROR(TAG_GPU, GPU_ZAP, "metadata bounds invalid (ehdr=%llu hashOff=%llu hashBytes=%llu)\n",
                  (unsigned long long)ehdr, (unsigned long long)hashOff,
                  (unsigned long long)hashBytes);
        return false;
    }

    QcomPasSource source = {};
    source.imageData = fw;
    source.imageSize = size;

    QcomPasMemOps ops = {};
    ops.mapCarveout = &ZapMapCarveout;
    ops.unmapCarveout = &ZapUnmapCarveout;
    ops.allocMeta = &ZapAllocMeta;
    ops.freeMeta = &ZapFreeMeta;
    ops.cleanDcache = &ZapClean;
    ops.barrier = &ZapBarrier;
    ZapCtx zapCtx = {meta_desc_out, nullptr};
    ops.context = &zapCtx;

    QcomPasRequest request = {};
    request.image = &image;
    request.source = &source;
    request.policy = &kQcomPasZapPolicy;
    request.pasId = kGpuPasId;
    request.carveoutPa = kZapPhys;
    request.carveoutSize = kZapBytes;

    const uint64_t start = mach_absolute_time();
    QcomPasResult result;
    const INT32 rc = qcomPasLoad(&request, &ops, &result);
    const uint32_t totalMs = MsSince(start);

    LOG_DEBUG(TAG_GPU, GPU_ZAP,
              "parsed a650_zap.elf: size=%llu phdrs=%u reloc=%u span=0x%llx meta=0x%llx(%lluB)\n",
              (unsigned long long)size, (unsigned)image.count, (unsigned)result.relocatable,
              (unsigned long long)result.imageSpan, (unsigned long long)result.metaPa,
              (unsigned long long)result.metaBytes);
    LOG_DEBUG(TAG_GPU, GPU_ZAP, "PAS_INIT_IMAGE(pas=%u): a0=%lld a1=0x%llx resumes=%u\n", kGpuPasId,
              (long long)result.scmStatus[QCOM_PAS_SCM_INIT_IMAGE],
              (unsigned long long)result.scmValue[QCOM_PAS_SCM_INIT_IMAGE],
              (unsigned)result.scmResumes[QCOM_PAS_SCM_INIT_IMAGE]);
    if (result.scmRc[QCOM_PAS_SCM_MEM_SETUP] != QCOM_PAS_STEP_UNUSED) {
        LOG_DEBUG(TAG_GPU, GPU_ZAP,
                  "PAS_MEM_SETUP(pas=%u pa=0x%llx len=0x%llx): a0=%lld a1=0x%llx resumes=%u\n",
                  kGpuPasId, (unsigned long long)kZapPhys,
                  (unsigned long long)result.imageSpan,
                  (long long)result.scmStatus[QCOM_PAS_SCM_MEM_SETUP],
                  (unsigned long long)result.scmValue[QCOM_PAS_SCM_MEM_SETUP],
                  (unsigned)result.scmResumes[QCOM_PAS_SCM_MEM_SETUP]);
    }
    LOG_DEBUG(TAG_GPU, GPU_ZAP,
              "PAS_AUTH_AND_RESET(pas=%u): a0=%lld a1=0x%llx resumes=%u total=%ums\n", kGpuPasId,
              (long long)result.scmStatus[QCOM_PAS_SCM_AUTH],
              (unsigned long long)result.scmValue[QCOM_PAS_SCM_AUTH],
              (unsigned)result.scmResumes[QCOM_PAS_SCM_AUTH], (unsigned)totalMs);

    if (rc != QcomPasOk) {
        LOG_ERROR(TAG_GPU, GPU_ZAP, "PAS 13 load failed: %s (rc=%d)\n", qcomPasStatusName(rc),
                  (int)rc);
        return false;
    }
    LOG_DEBUG(TAG_GPU, GPU_ZAP, "PAS 13 loaded %u segment(s), 0x%llx bytes\n",
              (unsigned)result.segments, (unsigned long long)result.loadedBytes);
    return true;
}

} // namespace
#endif // DAGU_GPU_KERNEL

A650Zap::A650Zap(GpuIo &io, GpuCp &cp) : io_(io), cp_(cp) {}

A650Zap::~A650Zap()
{
#ifdef DAGU_GPU_KERNEL
    if (meta_desc_) {
        auto *desc = static_cast<IOBufferMemoryDescriptor *>(meta_desc_);
        desc->complete();
        desc->release();
        meta_desc_ = nullptr;
    }
#endif
}

Result A650Zap::Load()
{
#ifndef DAGU_GPU_KERNEL
    (void)io_;
    (void)cp_;
    (void)meta_desc_;
    LOG_DEBUG(TAG_GPU, GPU_ZAP, "host build: zap unsupported\n");
    return Result::Unsupported;
#else
    const UINT32 trust_before = io_.Read(Window::Gpu, regs::kRbbmSecvidTrustCntl * 4);
    LOG_DEBUG(TAG_GPU, GPU_ZAP, "before leaveSecure: RBBM_SECVID_TRUST_CNTL(0x%x)=0x%x\n",
              regs::kRbbmSecvidTrustCntl, trust_before);

    if (ZapLoadPil(&meta_desc_)) {
        /* CP_SET_SECURE_MODE(0): PM4 TYPE7 opcode 0x66, payload 1 dword = 0 (GpuProbe.cpp:999-1003). */
        const UINT32 words[2] = { Pm4Type7(kCpSetSecureMode, 1u), 0u };
        const Result sr = cp_.SubmitDirect(words, 2u);
        io_.Barrier();
        const UINT32 trust_after = io_.Read(Window::Gpu, regs::kRbbmSecvidTrustCntl * 4);
        LOG_INFO(TAG_GPU, GPU_ZAP,
                 "ZAP exit secure mode Ok: CP_SET_SECURE_MODE(0)=%s RBBM_SECVID_TRUST_CNTL=0x%x (was 0x%x)\n",
                 ResultName(sr), trust_after, trust_before);
        return sr;
    }

    /* Fallback if SCM PAS 13 fails: try direct write RBBM_SECVID_TRUST_CNTL(0xF400)=0. */
    LOG_WARN(TAG_GPU, GPU_ZAP,
             "SCM PAS 13 failed; attempting direct fallback write RBBM_SECVID_TRUST_CNTL(0x%x)=0\n",
             regs::kRbbmSecvidTrustCntl);
    io_.Write(Window::Gpu, regs::kRbbmSecvidTrustCntl * 4, 0u);
    io_.Barrier();
    const UINT32 trust_after = io_.Read(Window::Gpu, regs::kRbbmSecvidTrustCntl * 4);
    LOG_WARN(TAG_GPU, GPU_ZAP,
             "after direct fallback: RBBM_SECVID_TRUST_CNTL=0x%x (was 0x%x)\n",
             trust_after, trust_before);
    return trust_after == 0 ? Result::Ok : Result::Unsupported;
#endif
}

} // namespace dagu_gpu

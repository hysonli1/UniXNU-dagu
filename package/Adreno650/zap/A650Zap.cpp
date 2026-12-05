/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Adreno 650 ZAP shader loader & TrustZone secure-mode exit.
 *
 * Adapted directly from SM8250_UniXNU-tb371fc/package/Tb371fcGpu/GpuProbe.cpp
 * lines 851-1004 (scmCall, cleanToPoc, zapLoad, leaveSecure) and matched to
 * dagu's stock DT pil_gpu_region@0x8681a000 (+0x2000, no-map). */
#include "A650Zap.h"
#include "A650Pm4.h"
#include "A650Regs.h"
#include "DebugUtil/DebugUtil.h"

#ifdef DAGU_GPU_KERNEL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <libkern/c++/OSSharedPtr.h>

extern "C" {
extern const unsigned char dagu_a650_zap_firmware[];
extern const unsigned long dagu_a650_zap_firmware_bytes;
extern uint64_t vm_first_phys, vm_last_phys;
boolean_t ml_set_interrupts_enabled(boolean_t);
}
#endif

namespace dagu_gpu {

#ifdef DAGU_GPU_KERNEL
namespace {

/* ARM_SMCCC_CALL_VAL(STD, SMC_64, OWNER_SIP, svc << 8 | cmd): PIL is service 2 (qcom_scm.h). */
constexpr uint64_t kScmPil(uint32_t cmd) { return 0x42000000ull | (0x02ull << 8) | cmd; }
constexpr uint32_t kGpuPasId = 13u;                  /* DT qcom,kgsl-hyp qcom,pas-id */
constexpr uint64_t kZapPhys  = 0x8681a000ull;        /* DT pil_gpu_region@8681a000, no-map */
constexpr uint64_t kZapBytes = 0x2000ull;

struct ScmRes {
    int64_t a0;
    uint64_t a1;
    uint32_t resumes;
};

uint32_t Le32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

uint16_t Le16(const uint8_t *p)
{
    return uint16_t(p[0] | (p[1] << 8));
}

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

/* SIP SMC (qcom_scm-smc.c, GpuProbe.cpp:851-871):
 * x0 = function, x1 = arginfo, x2.. = arguments;
 * INTERRUPTED (1) resumes with x0 = 1 and returned x6;
 * V2_EBUSY (-12) retries after 30 ms up to 20 times.
 * IRQs stay masked on this core across the call and its resumes. */
ScmRes ScmCall(uint64_t fn, uint64_t arginfo, uint64_t p0, uint64_t p1, uint64_t p2)
{
    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    ScmRes out{-1000, 0, 0};
    uint64_t first = fn;
    uint64_t a6 = 0;
    for (uint32_t resume = 0, busy = 0; resume < 10000; out.resumes = resume) {
        register uint64_t x0 asm("x0") = first;
        register uint64_t x1 asm("x1") = arginfo;
        register uint64_t x2 asm("x2") = p0;
        register uint64_t x3 asm("x3") = p1;
        register uint64_t x4 asm("x4") = p2;
        register uint64_t x5 asm("x5") = 0;
        register uint64_t x6 asm("x6") = a6;
        register uint64_t x7 asm("x7") = 0;
        __asm__ volatile(
            "smc #0"
            : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
              "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
            :
            : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
              "x16", "x17", "memory");
        if (x0 == 1) {
            first = 1;
            a6 = x6;
            ++resume;
            continue;
        }
        if (static_cast<int64_t>(x0) == -12 && busy++ < 20) {
            first = fn;
            a6 = 0;
            IODelay(30000);
            continue;
        }
        out.a0 = static_cast<int64_t>(x0);
        out.a1 = x1;
        out.resumes = resume;
        break;
    }
    ml_set_interrupts_enabled(was);
    return out;
}

/* qcom_mdt_load for a650_zap.elf (GpuProbe.cpp:904-994). */
bool ZapLoadPil(void **meta_desc_out)
{
    /* The PIL region must not overlap XNU-managed RAM: TrustZone locks it after auth. */
    if (kZapPhys + kZapBytes > vm_first_phys && kZapPhys < vm_last_phys) {
        LOG_S_ERROR(TAG_GPU, "zap",
                    "pil region 0x%llx+0x%llx overlaps XNU RAM [0x%llx..0x%llx]\n",
                    (unsigned long long)kZapPhys, (unsigned long long)kZapBytes,
                    (unsigned long long)vm_first_phys, (unsigned long long)vm_last_phys);
        return false;
    }

    const uint8_t *fw = dagu_a650_zap_firmware;
    const uint64_t size = static_cast<uint64_t>(dagu_a650_zap_firmware_bytes);
    if (!fw || size < 52 || fw[0] != 0x7f || fw[1] != 'E' || fw[2] != 'L' || fw[3] != 'F' || fw[4] != 1) {
        LOG_S_ERROR(TAG_GPU, "zap", "invalid ELF header (size=%llu)\n", (unsigned long long)size);
        return false;
    }

    const uint32_t phoff = Le32(fw + 28);
    const unsigned phent = Le16(fw + 42);
    const unsigned phnum = Le16(fw + 44);
    if (phent != 32 || phnum < 2 || phnum > 16 || phoff + uint64_t(phnum) * 32 > size) {
        LOG_S_ERROR(TAG_GPU, "zap", "invalid ELF phdr table (phoff=%u phent=%u phnum=%u)\n",
                    phoff, phent, phnum);
        return false;
    }

    auto ph = [&](unsigned i, unsigned field) -> uint32_t {
        return Le32(fw + phoff + i * 32 + field * 4); /* type off va pa filesz memsz flags */
    };
    if (ph(0, 0) == 1) {
        LOG_S_ERROR(TAG_GPU, "zap", "unexpected PT_LOAD at phdr[0]\n");
        return false;
    }

    unsigned hash = 0;
    for (unsigned i = 1; i < phnum && !hash; ++i) {
        if (((ph(i, 6) >> 24) & 7u) == 2u) hash = i;
    }
    if (!hash) {
        LOG_S_ERROR(TAG_GPU, "zap", "hash segment not found in ELF\n");
        return false;
    }

    uint64_t lo = ~0ull;
    uint64_t hi = 0;
    bool relocate = false;
    for (unsigned i = 0; i < phnum; ++i) {
        if (ph(i, 0) != 1 || ((ph(i, 6) >> 24) & 7u) == 2u || !ph(i, 5)) continue;
        if (ph(i, 6) & (1u << 27)) relocate = true;
        const uint64_t pa = ph(i, 3);
        lo = lo < pa ? lo : pa;
        const uint64_t end = (pa + ph(i, 5) + 0xfffu) & ~0xfffull;
        hi = hi > end ? hi : end;
    }
    if (lo >= hi || (hi - lo) > kZapBytes) {
        LOG_S_ERROR(TAG_GPU, "zap", "loadable span invalid (lo=0x%llx hi=0x%llx max=0x%llx)\n",
                    (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)kZapBytes);
        return false;
    }

    const uint64_t ehdr = ph(0, 4);
    const uint64_t hashBytes = ph(hash, 4);
    const uint64_t hashOff = ph(hash, 1);
    if (ehdr > size || hashOff + hashBytes > size || ehdr + hashBytes > 0x4000) {
        LOG_S_ERROR(TAG_GPU, "zap", "metadata bounds invalid (ehdr=%llu hashOff=%llu hashBytes=%llu)\n",
                    (unsigned long long)ehdr, (unsigned long long)hashOff, (unsigned long long)hashBytes);
        return false;
    }

    /* Metadata buffer: physically contiguous below 2^40, cleaned to PoC (GpuProbe.cpp:940-954). */
    const size_t metaBytes = static_cast<size_t>((ehdr + hashBytes + 0xfffu) & ~0xfffull);
    IOBufferMemoryDescriptor *metaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        metaBytes, 0xFFFFFFF000ULL);
    if (!metaDesc || metaDesc->prepare() != kIOReturnSuccess) {
        if (metaDesc) metaDesc->release();
        LOG_S_ERROR(TAG_GPU, "zap", "metadata buffer alloc/prepare failed (bytes=%zu)\n", metaBytes);
        return false;
    }
    if (*meta_desc_out) {
        auto *old = static_cast<IOBufferMemoryDescriptor *>(*meta_desc_out);
        old->complete();
        old->release();
    }
    *meta_desc_out = metaDesc;

    auto *meta = static_cast<uint8_t *>(metaDesc->getBytesNoCopy());
    const uint64_t metaPhys = metaDesc->getPhysicalSegment(0, nullptr);
    if (!meta || !metaPhys) {
        LOG_S_ERROR(TAG_GPU, "zap", "metadata VA/PA missing\n");
        return false;
    }

    for (uint64_t i = 0; i < ehdr; ++i) meta[i] = fw[i];
    for (uint64_t i = 0; i < hashBytes; ++i) meta[ehdr + i] = fw[hashOff + i];
    for (size_t i = static_cast<size_t>(ehdr + hashBytes); i < metaBytes; ++i) meta[i] = 0;
    CleanToPoc(meta, metaBytes);

    LOG_S_INFO(TAG_GPU, "zap",
               "parsed a650_zap.elf: size=%llu phdrs=%u reloc=%u span=0x%llx meta=0x%llx(%zuB)\n",
               (unsigned long long)size, phnum, relocate ? 1u : 0u,
               (unsigned long long)(hi - lo), (unsigned long long)metaPhys, metaBytes);

    /* 1. qcom_scm_pas_init_image: ARGS(2, VAL, RW). */
    uint64_t start = mach_absolute_time();
    ScmRes r = ScmCall(kScmPil(0x01u), 2u | (2u << 6), kGpuPasId, metaPhys, 0);
    const uint32_t initMs = MsSince(start);
    LOG_S_INFO(TAG_GPU, "zap", "PAS_INIT_IMAGE(pas=%u): a0=%lld a1=0x%llx resumes=%u ms=%u\n",
               kGpuPasId, (long long)r.a0, (unsigned long long)r.a1, r.resumes, initMs);
    if (r.a0 || r.a1) return false;

    /* 2. qcom_scm_pas_mem_setup: ARGS(3) (for relocatable image). */
    if (relocate) {
        start = mach_absolute_time();
        r = ScmCall(kScmPil(0x02u), 3u, kGpuPasId, kZapPhys, hi - lo);
        const uint32_t memMs = MsSince(start);
        LOG_S_INFO(TAG_GPU, "zap", "PAS_MEM_SETUP(pas=%u pa=0x%llx len=0x%llx): a0=%lld a1=0x%llx resumes=%u ms=%u\n",
                   kGpuPasId, (unsigned long long)kZapPhys, (unsigned long long)(hi - lo),
                   (long long)r.a0, (unsigned long long)r.a1, r.resumes, memMs);
        if (r.a0 || r.a1) return false;
    }

    /* 3. Copy loadable segments into pil_gpu_region@0x8681a000 and unmap BEFORE auth_and_reset. */
    {
        IODeviceMemory *m = IODeviceMemory::withRange(kZapPhys, kZapBytes);
        OSSharedPtr<IOMemoryMap> map;
        if (m) {
            map = OSSharedPtr<IOMemoryMap>(
                m->map(kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
            m->release();
        }
        if (!map) {
            LOG_S_ERROR(TAG_GPU, "zap", "failed to map pil_gpu_region 0x%llx+0x%llx\n",
                        (unsigned long long)kZapPhys, (unsigned long long)kZapBytes);
            return false;
        }
        auto *region = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        const uint64_t base = relocate ? lo : kZapPhys;
        for (unsigned i = 0; i < phnum; ++i) {
            if (ph(i, 0) != 1 || ((ph(i, 6) >> 24) & 7u) == 2u || !ph(i, 5)) continue;
            const uint64_t pa = ph(i, 3);
            const uint64_t at = pa - base;
            const uint64_t file = ph(i, 4);
            const uint64_t mem = ph(i, 5);
            const uint64_t off = ph(i, 1);
            if (pa < base || at + mem > kZapBytes || file > mem || off + file > size) {
                LOG_S_ERROR(TAG_GPU, "zap", "segment[%u] out of range (pa=0x%llx mem=0x%llx)\n",
                            i, (unsigned long long)pa, (unsigned long long)mem);
                return false;
            }
            for (uint64_t b = 0; b < file; ++b) region[at + b] = fw[off + b];
            for (uint64_t b = file; b < mem; ++b) region[at + b] = 0;
        }
        __asm__ volatile("dsb sy" ::: "memory");
    } /* CPU mapping released before TrustZone locks the region */

    /* 4. qcom_scm_pas_auth_and_reset: ARGS(1). */
    start = mach_absolute_time();
    r = ScmCall(kScmPil(0x05u), 1u, kGpuPasId, 0, 0);
    const uint32_t authMs = MsSince(start);
    LOG_S_INFO(TAG_GPU, "zap", "PAS_AUTH_AND_RESET(pas=%u): a0=%lld a1=0x%llx resumes=%u ms=%u\n",
               kGpuPasId, (long long)r.a0, (unsigned long long)r.a1, r.resumes, authMs);
    if (r.a0 || r.a1) return false;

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
    LOG_S_INFO(TAG_GPU, "zap", "host build: zap unsupported\n");
    return Result::Unsupported;
#else
    const UINT32 trust_before = io_.Read(Window::Gpu, regs::kRbbmSecvidTrustCntl * 4);
    LOG_S_INFO(TAG_GPU, "zap", "before leaveSecure: RBBM_SECVID_TRUST_CNTL(0x%x)=0x%x\n",
               regs::kRbbmSecvidTrustCntl, trust_before);

    if (ZapLoadPil(&meta_desc_)) {
        /* CP_SET_SECURE_MODE(0): PM4 TYPE7 opcode 0x66, payload 1 dword = 0 (GpuProbe.cpp:999-1003). */
        const UINT32 words[2] = { Pm4Type7(kCpSetSecureMode, 1u), 0u };
        const Result sr = cp_.SubmitDirect(words, 2u);
        io_.Barrier();
        const UINT32 trust_after = io_.Read(Window::Gpu, regs::kRbbmSecvidTrustCntl * 4);
        LOG_S_INFO(TAG_GPU, "zap",
                   "after leaveSecure: CP_SET_SECURE_MODE(0)=%s RBBM_SECVID_TRUST_CNTL=0x%x (was 0x%x)\n",
                   ResultName(sr), trust_after, trust_before);
        return sr;
    }

    /* Fallback if SCM PAS 13 fails: try direct write RBBM_SECVID_TRUST_CNTL(0xF400)=0. */
    LOG_S_WARN(TAG_GPU, "zap",
               "SCM PAS 13 failed; attempting direct fallback write RBBM_SECVID_TRUST_CNTL(0x%x)=0\n",
               regs::kRbbmSecvidTrustCntl);
    io_.Write(Window::Gpu, regs::kRbbmSecvidTrustCntl * 4, 0u);
    io_.Barrier();
    const UINT32 trust_after = io_.Read(Window::Gpu, regs::kRbbmSecvidTrustCntl * 4);
    LOG_S_INFO(TAG_GPU, "zap",
               "after direct fallback: RBBM_SECVID_TRUST_CNTL=0x%x (was 0x%x)\n",
               trust_after, trust_before);
    return trust_after == 0 ? Result::Ok : Result::Unsupported;
#endif
}

} // namespace dagu_gpu

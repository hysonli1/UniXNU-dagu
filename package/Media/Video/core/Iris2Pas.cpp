// SPDX-License-Identifier: GPL-2.0-only
/*
 * Iris2Pas.cpp - PAS 9 (venus) SCM boot: ELF32/ELF64 parsing, split venus.mdt + venus.bXX and
 * single-file venus.mbn loading, PAS_{INIT_IMAGE,MEM_SETUP,AUTH_AND_RESET,SHUTDOWN}.
 *
 * The SCM sequence and every numeric encoding are copied from the path that already boots on
 * this SoC family (package/Adreno650/kernel/zap/A650Zap.cpp:230-290, PAS 13) with the PAS id
 * parameterised to 9 and the region/product facts re-derived from the dagu DT.
 */
#include "Iris2Pas.h"

#ifndef DAGU_VIDEO_HOST_TEST
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSSharedPtr.h>

extern "C" {
boolean_t ml_set_interrupts_enabled(boolean_t);
}
#endif

namespace dagu_video {
namespace {

UINT32 FwLe32(const UINT8 *p)
{
    return UINT32(p[0]) | (UINT32(p[1]) << 8) | (UINT32(p[2]) << 16) |
           (UINT32(p[3]) << 24);
}

UINT16 FwLe16(const UINT8 *p)
{
    return UINT16(p[0]) | UINT16(UINT16(p[1]) << 8);
}

UINT64 FwLe64(const UINT8 *p)
{
    return UINT64(FwLe32(p)) | (UINT64(FwLe32(p + 4)) << 32);
}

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

UINT32 FwAlignUp(UINT32 v, UINT32 a)
{
    return (v + (a - 1u)) & ~(a - 1u);
}

#ifndef DAGU_VIDEO_HOST_TEST
/* ---------------------------------------------------------------------------------------------
 * Kernel default backend.  Physical access is done through a temporary device mapping of the
 * target range: the firmware destination (pil_video_region) is `no-map` DRAM that no kernel
 * mapping covers, exactly like the GPU ZAP region A650Zap.cpp maps before writing it.
 * ----------------------------------------------------------------------------------------- */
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

void PasCopyToPhys(void *, UINT64 pa, const UINT8 *src, UINT32 len)
{
    if (!src || len == 0) {
        return;
    }
    /* Cached XNU metadata buffer: write via its own cached VA (A650Zap.cpp:220-223) so
     * dc civac flushes the written bytes rather than evicting stale cache lines over WC writes. */
    if (UINT8 *alias = PasMetaAlias(pa, len)) {
        for (UINT32 i = 0; i < len; ++i) {
            alias[i] = src[i];
        }
        return;
    }
    const UINT64 page = 0x1000ull;
    const UINT64 base = pa & ~(page - 1ull);
    const UINT64 end = (pa + len + page - 1ull) & ~(page - 1ull);
    IODeviceMemory *m = IODeviceMemory::withRange(base, end - base);
    if (!m) {
        return;
    }
    OSSharedPtr<IOMemoryMap> map(m->map(kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
    m->release();
    if (!map) {
        return;
    }
    auto *dst = reinterpret_cast<volatile UINT8 *>(map->getVirtualAddress()) + (pa - base);
    for (UINT32 i = 0; i < len; ++i) {
        dst[i] = src[i];
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void PasZeroPhys(void *, UINT64 pa, UINT32 len)
{
    if (len == 0) {
        return;
    }
    if (UINT8 *alias = PasMetaAlias(pa, len)) {
        for (UINT32 i = 0; i < len; ++i) {
            alias[i] = 0;
        }
        return;
    }
    const UINT64 page = 0x1000ull;
    const UINT64 base = pa & ~(page - 1ull);
    const UINT64 end = (pa + len + page - 1ull) & ~(page - 1ull);
    IODeviceMemory *m = IODeviceMemory::withRange(base, end - base);
    if (!m) {
        return;
    }
    OSSharedPtr<IOMemoryMap> map(m->map(kIOMapAnywhere | kIOMapWriteCombineCache), OSNoRetain);
    m->release();
    if (!map) {
        return;
    }
    auto *dst = reinterpret_cast<volatile UINT8 *>(map->getVirtualAddress()) + (pa - base);
    for (UINT32 i = 0; i < len; ++i) {
        dst[i] = 0;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void PasCacheClean(void *, UINT64 pa, UINT32 len)
{
    if (len == 0) {
        return;
    }
    if (UINT8 *alias = PasMetaAlias(pa, len)) {
        PasCleanVaToPoc(alias, len);
        return;
    }
    /* no-map carveout segments were written through WriteCombine mappings and flushed by dsb sy
     * (identical to A650Zap.cpp:255-282). */
    __asm__ volatile("dsb sy" ::: "memory");
}

/* SIP SMC: A650Zap.cpp:82-127 (qcom_scm-smc.c contract). */
int PasScmCall(void *, UINT32 svc, UINT32 cmd, UINT32 arginfo, const UINT64 *args,
                  UINT32 nargs, UINT64 *ret0)
{
    const UINT64 fn = 0x42000000ull | (UINT64(svc) << 8) | UINT64(cmd & 0xFFu);
    const UINT64 p0 = nargs > 0 ? args[0] : 0ull;
    const UINT64 p1 = nargs > 1 ? args[1] : 0ull;
    const UINT64 p2 = nargs > 2 ? args[2] : 0ull;

    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    int rc = -1;
    UINT64 a0 = 0;
    UINT64 a1 = 0;
    UINT32 resumes = 0;
    UINT64 first = fn;
    UINT64 x6in = 0;

    for (UINT32 resume = 0, busy = 0; resume < 10000;) {
        register UINT64 x0 asm("x0") = first;
        register UINT64 x1 asm("x1") = arginfo;
        register UINT64 x2 asm("x2") = p0;
        register UINT64 x3 asm("x3") = p1;
        register UINT64 x4 asm("x4") = p2;
        register UINT64 x5 asm("x5") = 0;
        register UINT64 x6 asm("x6") = x6in;
        register UINT64 x7 asm("x7") = 0;
        __asm__ volatile("smc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6),
                           "+r"(x7)
                         :
                         : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17",
                           "memory");
        if (x0 == 1) {
            first = 1;
            x6in = x6;
            ++resume;
            continue;
        }
        if (static_cast<INT64>(x0) == -12 && busy++ < 20) {
            first = fn;
            x6in = 0;
            IODelay(30000);
            continue;
        }
        a0 = x0;
        a1 = x1;
        resumes = resume;
        rc = 0;
        break;
    }

    ml_set_interrupts_enabled(was);
    IOLog("DAGU-VIDEO: scm fn=0x%llx arginfo=0x%x p0=0x%llx p1=0x%llx p2=0x%llx -> a0=%lld a1=0x%llx resumes=%u\n",
          (unsigned long long)fn, (unsigned)arginfo, (unsigned long long)p0,
          (unsigned long long)p1, (unsigned long long)p2,
          (long long)a0, (unsigned long long)a1, (unsigned)resumes);
    if (ret0) {
        *ret0 = a1;
    }
    return (rc == 0 && a0 == 0 && a1 == 0) ? 0 : -1;
}

constexpr Iris2Pas::ScmOps kPasKernelOps = {&PasScmCall, &PasCopyToPhys, &PasZeroPhys,
                                            &PasCacheClean, nullptr};

bool PasEnsureKernelMetaBuf(UINT32 size, UINT64 *out_pa, UINT32 *out_size)
{
    if (g_pas_meta_desc && g_pas_meta_va && g_pas_meta_pa != 0u && g_pas_meta_size >= size) {
        *out_pa = g_pas_meta_pa;
        *out_size = g_pas_meta_size;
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
        size, 0x000000FFFFFFF000ULL);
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
    g_pas_meta_size = size;
    *out_pa = pa;
    *out_size = size;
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
    ops_ = &kPasKernelOps;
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

int Iris2Pas::CallScm(UINT32 cmd, UINT32 arginfo, const UINT64 *args, UINT32 nargs,
                      UINT64 *ret0)
{
    ++scm_calls_;
    return ops_->scm_call(ops_->ctx, kScmServiceSip, cmd, arginfo, args, nargs, ret0);
}

/* -------------------------------------------------------------------------------------- ELF --- */
bool Iris2Pas::ParseEhdr(const UINT8 *data, UINT32 size, ElfInfo *out)
{
    if (!data || !out || size < 52u) {
        return false;
    }
    if (data[0] != 0x7fu || data[1] != 'E' || data[2] != 'L' || data[3] != 'F') {
        return false;
    }
    if (data[5] != 1u) { /* ELFDATA2LSB only: the firmware is little-endian */
        return false;
    }
    if (data[4] == 1u) {
        if (size < 52u) {
            return false;
        }
        out->is64 = false;
        out->phoff = FwLe32(data + 28);
        out->phentsize = FwLe16(data + 42);
        out->phnum = FwLe16(data + 44);
        if (out->phentsize != 32u) {
            return false;
        }
    } else if (data[4] == 2u) {
        if (size < 64u) {
            return false;
        }
        out->is64 = true;
        out->phoff = FwLe64(data + 32);
        out->phentsize = FwLe16(data + 54);
        out->phnum = FwLe16(data + 56);
        if (out->phentsize != 56u) {
            return false;
        }
    } else {
        return false;
    }
    out->file_size = size;
    if (out->phnum == 0u || out->phnum > kMaxPhdrs) {
        return false;
    }
    if (out->phoff < (out->is64 ? 64u : 52u)) {
        return false;
    }
    if (out->phoff + UINT64(out->phnum) * UINT64(out->phentsize) > UINT64(size)) {
        return false;
    }
    return true;
}

bool Iris2Pas::ReadPhdr(const UINT8 *data, UINT32 size, const ElfInfo &elf, UINT32 index,
                        Phdr *out)
{
    if (!data || !out || index >= elf.phnum) {
        return false;
    }
    const UINT64 at = elf.phoff + UINT64(index) * UINT64(elf.phentsize);
    if (at + elf.phentsize > UINT64(size)) {
        return false;
    }
    const UINT8 *p = data + at;
    out->type = FwLe32(p);
    if (elf.is64) {
        out->flags = FwLe32(p + 4);
        out->offset = FwLe64(p + 8);
        out->paddr = FwLe64(p + 24);
        out->filesz = FwLe64(p + 32);
        out->memsz = FwLe64(p + 40);
    } else {
        out->offset = FwLe32(p + 4);
        out->paddr = FwLe32(p + 12);
        out->filesz = FwLe32(p + 16);
        out->memsz = FwLe32(p + 20);
        out->flags = FwLe32(p + 24);
    }
    return true;
}

bool Iris2Pas::IsLoadable(const Phdr &p)
{
    /* Same predicate as A650Zap.cpp:167: PT_LOAD with a non-empty memory image, hash segment
     * excluded. */
    return p.type == 1u && p.memsz != 0u && !IsHashSegment(p);
}

bool Iris2Pas::IsHashSegment(const Phdr &p)
{
    return ((p.flags >> 24) & 7u) == kQcomMdtTypeHash;
}

bool Iris2Pas::IsRelocatable(const Phdr &p)
{
    return (p.flags & (1u << kQcomMdtRelocatable)) != 0u;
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

/* ----------------------------------------------------------------------------- LOAD AND BOOT --- */
int Iris2Pas::LoadAndBoot(UINT64 carveout_pa, UINT32 carveout_size,
                          UINT32 *out_loaded_bytes)
{
    loaded_bytes_ = 0;
    image_pa_ = 0;
    image_span_ = 0;
    meta_bytes_ = 0;
    split_mdt_ = false;
    if (out_loaded_bytes) {
        *out_loaded_bytes = 0;
    }
    if (!Valid()) {
        return kErrNotInitialised;
    }
    if (carveout_pa == 0u || carveout_size < (2u * kMetaReserve)) {
        return kErrArgument;
    }
    const UINT64 carveout_end = carveout_pa + UINT64(carveout_size);
    if (carveout_end < carveout_pa) {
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
    split_mdt_ = split;

    ElfInfo elf;
    if (!hdr->data || !ParseEhdr(hdr->data, hdr->size, &elf)) {
        return kErrBadElf;
    }

    /* 2. Program headers, hash segment and the loadable span. */
    Phdr phdrs[kMaxPhdrs];
    INT32 hash_index = -1;
    UINT64 lo = ~0ull;
    UINT64 hi = 0;
    bool relocatable = false;
    bool any_loadable = false;

    for (UINT32 i = 0; i < elf.phnum; ++i) {
        if (!ReadPhdr(hdr->data, hdr->size, elf, i, &phdrs[i])) {
            return kErrBadElf;
        }
        const Phdr &p = phdrs[i];
        if (IsHashSegment(p)) {
            if (hash_index < 0) {
                hash_index = INT32(i);
            }
            continue;
        }
        if (!IsLoadable(p)) {
            continue;
        }
        if (p.filesz > p.memsz) {
            return kErrBadElf;
        }
        if (IsRelocatable(p)) {
            relocatable = true;
        }
        if (p.paddr < lo) {
            lo = p.paddr;
        }
        if (p.paddr + p.memsz < p.paddr) {
            return kErrOutOfRange; /* wrap */
        }
        if (p.paddr + p.memsz > hi) {
            hi = p.paddr + p.memsz;
        }
        any_loadable = true;
    }
    if (!any_loadable || lo >= hi) {
        return kErrBadElf;
    }
    if (hash_index < 0) {
        return kErrNoHashSegment;
    }

    /* 3. Placement. A pre-linked image (its p_paddr already lands inside the carveout) is copied
     * to exactly those addresses; anything else is treated as position-independent and packed
     * at the region base (PAS_MEM_SETUP then tells TZ where it went). Both reduce to one
     * formula with placement_base. */
    UINT64 placement_base = lo;
    if (lo >= carveout_pa && hi <= carveout_end) {
        placement_base = carveout_pa;
    } else {
        relocatable = true;
    }

    /* 4. Metadata buffer: caller override, or (in kernel builds) a separate contiguous DMA buffer
     * outside the 5 MiB carveout (real SM8250 venus.mdt spans 0x4FF020 = 5116 KiB, leaving only
     * 4 KiB at the carveout tail!), or tail-of-carveout fallback in host tests. */
    UINT64 meta_pa = carveout_pa + UINT64(carveout_size) - UINT64(kMetaReserve);
    UINT32 meta_size = kMetaReserve;
    if (meta_pa_override_ != 0u && meta_size_override_ != 0u) {
        meta_pa = meta_pa_override_;
        meta_size = meta_size_override_;
        if (meta_pa + meta_size < meta_pa) {
            return kErrArgument;
        }
    }
#if !defined(DAGU_VIDEO_HOST_TEST)
    else if (ops_ == &kPasKernelOps) {
        if (!PasEnsureKernelMetaBuf(kMetaReserve, &meta_pa, &meta_size)) {
            return kErrMetaTooLarge;
        }
    }
#endif
    const UINT64 usable_end = (meta_pa >= carveout_pa && meta_pa < carveout_end) ? meta_pa
                                                                                   : carveout_end;

    /* 5. Range check every loadable segment before writing a single byte. */
    image_pa_ = carveout_pa;
    for (UINT32 i = 0; i < elf.phnum; ++i) {
        const Phdr &p = phdrs[i];
        if (!IsLoadable(p)) {
            continue;
        }
        if (p.paddr < placement_base) {
            return kErrOutOfRange;
        }
        const UINT64 dest = carveout_pa + (p.paddr - placement_base);
        if (dest < carveout_pa || dest + p.memsz < dest || dest + p.memsz > usable_end) {
            return kErrOutOfRange;
        }
    }
    /* The span reported to TZ (and the last image number for diagnostics). */
    {
        const UINT64 span = (hi - placement_base + 0xFFFull) & ~0xFFFull;
        if (span == 0u || span > UINT64(carveout_size)) {
            return kErrOutOfRange;
        }
        image_span_ = UINT32(span);
    }

    /* 6. Metadata = ELF header + program header table + hash segment, page padded. Split images
     * keep the header in the .mdt and the hash in its own .bNN (request_firmware_into_buf
     * semantics: the whole segment file is the segment). */
    const UINT32 ehdr_len = UINT32(elf.phoff + UINT64(elf.phnum) * UINT64(elf.phentsize));
    const Phdr &hash = phdrs[hash_index];
    const UINT8 *hash_src = nullptr;
    UINT32 hash_len = 0;
    const DaguVideoFwSegment *hash_file = nullptr;
    if (split) {
        hash_file = FindSegmentFile(table, hdr->name, UINT32(hash_index));
        if (!hash_file || !hash_file->data || hash_file->size < hash.filesz) {
            return kErrSegmentMissing;
        }
        hash_src = hash_file->data;
        hash_len = UINT32(hash.filesz);
    } else {
        if (hash.offset + hash.filesz > UINT64(hdr->size) || hash.filesz == 0u) {
            return kErrBadElf;
        }
        hash_src = hdr->data + hash.offset;
        hash_len = UINT32(hash.filesz);
    }
    if (ehdr_len > hdr->size) {
        return kErrBadElf;
    }
    const UINT32 meta_bytes = FwAlignUp(ehdr_len + hash_len, 0x1000u);
    if (meta_bytes == 0u || meta_bytes > meta_size) {
        return kErrMetaTooLarge;
    }
    if (meta_pa >= carveout_pa && meta_pa < carveout_end && meta_pa + meta_bytes > carveout_end) {
        return kErrMetaTooLarge;
    }
    meta_bytes_ = meta_bytes;

    /* 7. PAS_INIT_IMAGE: build the metadata, clean it, hand its physical address to TZ. */
    ops_->zero_phys(ops_->ctx, meta_pa, meta_bytes);
    ops_->copy_to_phys(ops_->ctx, meta_pa, hdr->data, ehdr_len);
    if (hash_len) {
        ops_->copy_to_phys(ops_->ctx, meta_pa + ehdr_len, hash_src, hash_len);
    }
    ops_->cache_clean(ops_->ctx, meta_pa, meta_bytes);

    {
        const UINT64 args[2] = {UINT64(kPasIdVenus), meta_pa};
        UINT64 ret0 = 0;
        int rc = CallScm(kPasCmdInitImage, kArgInfoInitImage, args, 2u, &ret0);
        if (rc != 0 || ret0 != 0u) {
            return kErrScmInitImage;
        }
    }

    /* 8. PAS_MEM_SETUP for a relocatable image. */
    if (relocatable) {
        const UINT64 args[3] = {UINT64(kPasIdVenus), carveout_pa, UINT64(image_span_)};
        UINT64 ret0 = 0;
        int rc = CallScm(kPasCmdMemSetup, kArgInfoMemSetup, args, 3u, &ret0);
        if (rc != 0 || ret0 != 0u) {
            return kErrScmMemSetup;
        }
    }

    /* 9. Copy every PT_LOAD segment into place, zero the bss tail, clean. Nothing outside
     * [carveout_pa, usable_end) is ever written: the checks in step 5 already proved it. */
    UINT32 total = 0;
    for (UINT32 i = 0; i < elf.phnum; ++i) {
        const Phdr &p = phdrs[i];
        if (!IsLoadable(p)) {
            continue;
        }
        const UINT64 dest = carveout_pa + (p.paddr - placement_base);
        if (p.filesz != 0u) {
            const UINT8 *src = nullptr;
            UINT32 src_len = 0;
            if (split) {
                const DaguVideoFwSegment *seg = FindSegmentFile(table, hdr->name, i);
                if (!seg || !seg->data || seg->size < p.filesz) {
                    return kErrSegmentMissing;
                }
                src = seg->data;
                src_len = UINT32(p.filesz);
            } else {
                if (p.offset + p.filesz > UINT64(hdr->size)) {
                    return kErrBadElf;
                }
                src = hdr->data + p.offset;
                src_len = UINT32(p.filesz);
            }
            ops_->copy_to_phys(ops_->ctx, dest, src, src_len);
        }
        if (p.memsz > p.filesz) {
            ops_->zero_phys(ops_->ctx, dest + p.filesz, UINT32(p.memsz - p.filesz));
        }
        ops_->cache_clean(ops_->ctx, dest, UINT32(p.memsz));
        total += UINT32(p.memsz);
    }
    loaded_bytes_ = total;

    /* 10. PAS_AUTH_AND_RESET: from here on TZ owns the region. */
    {
        const UINT64 args[1] = {UINT64(kPasIdVenus)};
        UINT64 ret0 = 0;
        int rc = CallScm(kPasCmdAuthAndReset, kArgInfoOneArg, args, 1u, &ret0);
        if (rc != 0 || ret0 != 0u) {
            return kErrScmAuthAndReset;
        }
    }

    booted_ = true;
    if (out_loaded_bytes) {
        *out_loaded_bytes = loaded_bytes_;
    }
    return kOk;
}

int Iris2Pas::Shutdown()
{
    if (!Valid()) {
        return kErrNotInitialised;
    }
    if (!booted_) {
        return kErrNotBooted;
    }
    const UINT64 args[1] = {UINT64(kPasIdVenus)};
    UINT64 ret0 = 0;
    const int rc = CallScm(kPasCmdShutdown, kArgInfoOneArg, args, 1u, &ret0);
    if (rc != 0 || ret0 != 0u) {
        return kErrScmShutdown;
    }
    booted_ = false;
#if !defined(DAGU_VIDEO_HOST_TEST)
    if (ops_ == &kPasKernelOps) {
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

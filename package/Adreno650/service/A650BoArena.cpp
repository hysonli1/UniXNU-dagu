/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650BoArena.h"
#include "A650SmmuPageTable.h"   /* GAP-10：leaf 编码只留一处（日志里也用它） */
#include "DebugUtil/DebugUtil.h"
#include "DebugUtil/DebugTrace.h"   /* TRACE_SPAN_BEGIN/END：BO 热路径的机读时序 */

#ifdef DAGU_GPU_KERNEL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/task.h>            /* kernel_task（Contig 背衬的物理掩码分配） */
#include <arm/caches_internal.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-volatile"
#include <kern/cpu_data.h>
#pragma clang diagnostic pop
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" uint64_t gPhysBase, gPhysSize;   /* phystokv 覆盖的内核 DRAM 范围，范围外会 panic */
/* v116：`dagu-gpu-manifest-seed` 的读取入口。
 * 签名必须与 pexpert/pexpert.h:347 的官方声明**逐字同型**
 *   `boolean_t PE_parse_boot_argn(const char *, void *, int)`
 * （boolean_t 就是 int）。IOKit 头可能把 pexpert.h 拉进来，extern "C" 下
 * 参数相同、返回值不同（旧写法 BOOL=bool + UINT32 长度）会编译失败，故一律用官方类型。 */
extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
#endif

namespace dagu_gpu {
namespace {
constexpr UINT64 kPageSize = 0x1000;   /* 4 KiB —— 本内核 ARM_PGBYTES=4096（R1 证据，见 PLAN §3.2）*/

#ifdef DAGU_GPU_KERNEL
/* 对连续物理页区间 [physical, physical + bytes) 执行 CPU D-cache clean+invalidate
 * （dc civac via phystokv + dsb sy），对齐 SM8250_UniXNU-tb371fc/drivers/Adreno650/NativeAdrenoCpu.cpp。
 * 不走 Apple Coherent-I/O 捷径（flush_dcache64 在某些配置下可能跳过非一致 DMA）。 */
void MaintainPhysicalRange(UINT64 physical, BYTES bytes)
{
    if (!physical || !bytes || ((physical | (UINT64)bytes) & (kPageSize - 1)) ||
        physical > ~0ull - (UINT64)bytes) {
        return;
    }
    /* 每批最多 64 页关抢占一次，避免大表面（如 3048x2032 = 5952 页）长时间关闭抢占；
     * 批末 dsb sy 在发射核上完成本批全部 dc civac。 */
    for (UINT64 offset = 0; offset < (UINT64)bytes; ) {
        disable_preemption();
        uint64_t ctr = 0;
        __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
        const size_t line = (size_t)4u << ((ctr >> 16) & 15u);
        if (!line || line > kPageSize) {
            enable_preemption();
            return;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        for (unsigned run = 0; run < 64u && offset < (UINT64)bytes; ++run, offset += kPageSize) {
            const uint64_t page = (uint64_t)(physical + offset);
            /* 内核 DRAM 之外的物理页（如固件 framebuffer 设备内存）映射为 uncached，
             * 无缓存行可维护且 phystokv 会 panic。 */
            if (page < gPhysBase || page - gPhysBase >= gPhysSize) continue;
            const vm_offset_t alias = phystokv(page);
            if (!alias) {
                __asm__ volatile("dsb sy" ::: "memory");
                enable_preemption();
                return;
            }
            for (uintptr_t addr = (uintptr_t)alias, end = (uintptr_t)alias + kPageSize;
                 addr < end; addr += line) {
                __asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
            }
        }
        __asm__ volatile("dsb sy" ::: "memory");
        enable_preemption();
    }
}
#endif

/* handle = (generation << 32) | (slot + 1)：非零、可校验、slot 复用时旧句柄失效。 */
[[maybe_unused]] UINT64 MakeHandle(UINT32 slot, UINT32 generation)
{
    return ((UINT64)generation << 32) | (UINT64)(slot + 1);
}
/* 不再提供 HandleSlot(handle) → entries_ 索引这条路径：对任意 u64 它都能算出
 * 0xFFFFFFFF 这类值，是 GAP-01 越界访问的来源。所有查找一律走 SlotLocked()
 * 的整 64 位比较。 */
} // namespace

/* ---- F3 / C2：元数据锁 ----------------------------------------------------
 * 只在内核构建里有实体；host 构建是空实现（单线程单测，且不能链接 IOKit）。
 * 铁律：持锁区间内**只**碰 entries_/generations_/live_/next_kernel_iova_。
 * IOMallocContiguous、IODeviceMemory::map、descriptor->release()、
 * smmu_->Map/Unmap（会做 MMIO 并且自己带锁）、LOG_* 一律放到锁外。 */
VOID A650BoArena::LockAcquire()
{
#ifdef DAGU_GPU_KERNEL
    if (lock_) IOLockLock(static_cast<IOLock *>(lock_));
#endif
}

VOID A650BoArena::LockRelease()
{
#ifdef DAGU_GPU_KERNEL
    if (lock_) IOLockUnlock(static_cast<IOLock *>(lock_));
#endif
}

Result A650BoArena::Init(GpuSmmu *smmu, UINT32 outputBits)
{
    if (!smmu) return Result::Argument;
    /* 物理地址位宽只用于段校验（paLimit = 1 << outputBits）。下限 32 是因为 SMMU 的
     * TTBR 叶子至少覆盖 4 GiB 空间；上限 48 是 ARMv8 的物理地址上限（再大属于
     * "客户端把 output_bits 传坏了"，宁可在 bring-up 就拒绝）。
     * `outputBits` 有默认值，既有 `Init(smmu)` 调用点保持兼容。 */
    if (outputBits < 32 || outputBits > 48) {
        LOG_ERROR(TAG_GPU, GPU_BO, "arena Init: bad output_bits=%u (want 32..48)\n", outputBits);
        return Result::Argument;
    }
#ifdef DAGU_GPU_KERNEL
    /* 锁在这里建一次：之后所有依赖它的路径（Alloc/Map/Free/Lookup…）都不做
     * 可能失败的懒初始化。建不起来是致命的（等于完全没有互斥），直接失败，
     * 让 device bring-up 当场报错，而不是悄悄退化成竞态版。 */
    if (!lock_) {
        lock_ = IOLockAlloc();
        if (!lock_) {
            LOG_ERROR(TAG_GPU, GPU_BO, "arena Init: IOLockAlloc failed (no mutex)\n");
            return Result::MemoryFailed;
        }
    }
#endif
    smmu_ = smmu;
    output_bits_ = outputBits;
    return Result::Ok;
}

/* 在锁内按 handle 找条目。句柄是客户端给的 u64：这里整 64 位逐项比较，
 * 永不用 HandleSlot() 的结果做索引（旧代码那条路能拿到 0xFFFFFFFF 越界）。 */
A650BoArena::Entry *A650BoArena::SlotLocked(UINT64 handle)
{
    if (!handle) return nullptr;
    /* O(1)：handle 的低 32 位就是 slot + 1（MakeHandle 的编码），所以一次寻址，
     * 再用**整 64 位**比较确认 generation（槽位复用后旧句柄必须失效）。
     * low == 0 与 low > kMaxBo 都是伪造/越界句柄：直接拒绝，绝不拿它当下标。
     * kMaxBo (2048) 远小于 0xC0DE（隧道 mailbox 的 clientMemoryForType type），
     * 所以 token = slot + 1 永远撞不上 mailbox。 */
    const UINT32 low = (UINT32)(handle & 0xFFFFFFFFull);
    if (low == 0 || low > kMaxBo) return nullptr;
    Entry &e = entries_[low - 1];
    return e.handle == handle ? &e : nullptr;
}

/* F2：归属判定。`owner == nullptr` 只留给内核自检 / 诊断（Publish 的
 * AllocMapped 缓冲、host 单测），此时不做比较。 */
BOOL A650BoArena::OwnedByLocked(const Entry &e, const void *owner)
{
    if (!owner) return true;
    return e.owner_client == owner;
}

VOID A650BoArena::MaintainSpans(const Extent *segs, UINT32 seg_count, UINT64 pa, BYTES bytes)
{
#ifdef DAGU_GPU_KERNEL
    if (segs && seg_count > 0) {
        for (UINT32 i = 0; i < seg_count; ++i) {
            MaintainPhysicalRange(segs[i].pa, (BYTES)segs[i].bytes);
        }
    } else if (pa && bytes) {
        MaintainPhysicalRange(pa, bytes);
    }
#else
    (void)segs;
    (void)seg_count;
    (void)pa;
    (void)bytes;
#endif
}

/* ---- v116：`dc civac` 的**子区间**版本 ----------------------------------------
 * v115b 只有一个全范围版本 `MaintainSpans`：BO 多大就刷多大。真机上一次提交
 * 只改一个 3048x2032 表面里的几百 KB，剩下几万页刷了也是白刷（Perfetto 里
 * CacheMaint 占 85%+ 的 CPU）。这里按 manifest 给的字节区间把活落到具体段上：
 *
 *   段内物理连续 ⇒ [byte_off, byte_off+byte_len) 与某段的重叠区间可以一次
 *   `MaintainPhysicalRange(seg.pa + (lo - seg_lo), hi - lo)` 刷完，段外一个
 *   字节都不碰。同时保留全范围语义（调用方传 0, total_bytes 即可），所以
 *   `MaintainSpans` 完全可以由它顶替。
 *
 * 两条硬要求：
 *   ① 边界按 4 KiB 圆整 —— `MaintainPhysicalRange` 遇到非页对齐直接返回，
 *      而 manifest 的区间本来就是页粒度，这里只是把裁剪结果重新按页对齐；
 *   ② 每段一次 `dsb sy`（由 MaintainPhysicalRange 内部负责）：不能在段之间
 *      只发一次，否则“已写完”的那一段可能在 dsb 之前被乱序重排到未完成。 */
VOID A650BoArena::MaintainSpansRange(const Extent *extents, UINT32 count, UINT64 base_pa,
                                     UINT64 total_bytes, UINT64 byte_off, UINT64 byte_len)
{
#ifdef DAGU_GPU_KERNEL
    if (!total_bytes || !byte_len || byte_off >= total_bytes) return;
    if (byte_len > total_bytes - byte_off) byte_len = total_bytes - byte_off;
    const UINT64 want_lo = byte_off;
    const UINT64 want_hi = byte_off + byte_len;
    if (extents && count) {
        UINT64 cursor = 0;
        for (UINT32 i = 0; i < count; ++i) {
            const UINT64 seg_lo = cursor;
            const UINT64 seg_hi = cursor + (UINT64)extents[i].bytes;
            cursor = seg_hi;
            if (seg_hi <= want_lo) continue;
            if (seg_lo >= want_hi) break;         /* 段表按物理顺序排好，后面的段不可能命中 */
            UINT64 lo = want_lo > seg_lo ? want_lo : seg_lo;
            UINT64 hi = want_hi < seg_hi ? want_hi : seg_hi;
            lo &= ~(UINT64)(kPageSize - 1);        /* 向小对齐：宁可多刷一页 */
            hi = (hi + (UINT64)kPageSize - 1) & ~(UINT64)(kPageSize - 1);
            if (hi > seg_hi) hi = seg_hi;
            if (hi <= lo) continue;
            MaintainPhysicalRange(extents[i].pa + (lo - seg_lo), (BYTES)(hi - lo));
        }
    } else if (base_pa) {
        UINT64 lo = want_lo & ~(UINT64)(kPageSize - 1);
        UINT64 hi = (want_hi + (UINT64)kPageSize - 1) & ~(UINT64)(kPageSize - 1);
        if (hi > total_bytes) hi = total_bytes;
        if (hi > lo) MaintainPhysicalRange(base_pa + lo, (BYTES)(hi - lo));
    }
#else
    (void)extents;
    (void)count;
    (void)base_pa;
    (void)total_bytes;
    (void)byte_off;
    (void)byte_len;
#endif
}

VOID A650BoArena::MaintainEntryCache(const Entry &e)
{
    MaintainSpans(e.extents, e.extent_count, e.pa, e.bytes);
}

/* ---- care 索引：登记 / 摘除都是 O(1)，且**不加锁**（调用点已持锁）----
 * 不变式：care_pos_[care_slots_[i]] == i；不在册的槽 care_pos_ == kNoCare。
 * 只维护"谁需要刷 cache"，不碰条目其它字段，所以和 SlotLocked/InsertEntry 的
 * 元数据区是同一把锁下的同一批数据。 */
VOID A650BoArena::CareAddLocked(UINT32 slot)
{
    if (slot >= kMaxBo) return;
    /* 已在册？不能用 `care_pos_[slot] != kNoCare` 单独判：gArena 是全局对象，care_pos_
     * 的初始状态是**零填充**（0 恰好等于"下标 0"），所以唯一可靠的判据是
     * "pos 落在 care_count_ 内 **且** care_slots_[pos] 就是它自己"。 */
    if (care_pos_[slot] < care_count_ && care_slots_[care_pos_[slot]] == (UINT16)slot) return;
    care_slots_[care_count_] = (UINT16)slot;
    care_pos_[slot] = (UINT16)care_count_;
    ++care_count_;
}

VOID A650BoArena::CareRemoveLocked(UINT32 slot)
{
    if (slot >= kMaxBo || care_count_ == 0) return;
    const UINT16 pos = care_pos_[slot];
    /* 同 CareAddLocked：零填充的初值必须被判成"不在册"，否则 last = care_count_ - 1
     * 会在 care_count_ == 0 时下溢（曾经把 care_slots_[0xFFFFFFFF] 读成野地址）。 */
    if (pos >= care_count_ || care_slots_[pos] != (UINT16)slot) return;
    const UINT32 last = care_count_ - 1u;
    const UINT16 moved = care_slots_[last];
    care_slots_[pos] = moved;          /* swap-remove：末尾元素填洞 */
    care_pos_[moved] = pos;
    care_pos_[slot] = kNoCare;
    care_count_ = last;
}

/* 纯逻辑段表构建（host 可编译、可单测）。逐页物理地址 → 相邻合并 → Extent[]。
 * 三条判据都在这里：
 *   ① 每个 pa 必须非 0、4 KiB 对齐（getPhysicalSegment 给 0 表示这页还没 wire）；
 *   ② pa + 4 KiB 不得越过 paLimit（SMMU 叶子只有 output_bits 位，越界的 PTE 写不进）；
 *   ③ 段数不得超过 cap（= 比 kMaxExtents 更碎就明确失败，而不是写爆段表）。
 *
 * v111：`out == nullptr` = **只校验 + 计数**模式。校验与合并逻辑只有这一份，所以
 * “先数一遍 runs、再按 runs 精确分配段表写一遍”不可能数出与写不同的段数；
 * 计数模式下 `cap` 判据照生效（runs > cap 仍返回 MemoryFailed）。 */
Result A650BoArena::BuildSpans(const UINT64 *pas, UINT32 pages, UINT64 paLimit,
                               Extent *out, UINT32 cap, UINT32 *outCount)
{
    if (!pas || !outCount || !pages || !cap) return Result::Argument;
    if (paLimit <= (UINT64)kPageSize) return Result::Argument;
    UINT32 n = 0;
    UINT64 last_pa = 0;          /* 上一段的起点与长度（计数模式下 out 不可写，用它判合并） */
    UINT32 last_bytes = 0;
    for (UINT32 i = 0; i < pages; i++) {
        const UINT64 pa = pas[i];
        if (!pa || (pa & ((UINT64)kPageSize - 1))) return Result::Argument;
        if (pa > paLimit - (UINT64)kPageSize) return Result::Argument;
        if (n && pa == last_pa + (UINT64)last_bytes) {
            last_bytes += (UINT32)kPageSize;
            if (out) out[n - 1].bytes = last_bytes;
            continue;
        }
        if (n >= cap) return Result::MemoryFailed;
        if (out) {
            out[n].pa       = pa;
            out[n].bytes    = (UINT32)kPageSize;
            out[n].reserved = 0;
        }
        last_pa    = pa;
        last_bytes = (UINT32)kPageSize;
        ++n;
    }
    *outCount = n;
    return n ? Result::Ok : Result::Argument;
}

/* BO 分配参数的**唯一**校验入口（设备路径与 host 测试共用）。
 * 契约与官方 NativeAdrenoUserClient.cpp:250-252 完全一致：
 *   bytes 非 0 且 4 KiB 整数倍、不超过单 BO 上限、align_log2 ∈ [12,24]。
 * ★ 本函数**只校验、不圆整**：客户端请求 0x5000 就必须分配 0x5000（R1 的根因就是
 *   旧实现按 0x4000 粒度把 0x5000 静默圆成 0x8000，而 Turnip 的 VA 树只前进 0x5000）。 */
Result A650BoArena::ValidateAlloc(BYTES bytes, UINT32 align_log2)
{
    if (!bytes) return Result::Argument;
    if (bytes & (BYTES)(kPageSize - 1)) return Result::Argument;   /* 非 4 KiB 对齐：拒绝，不圆整 */
    if (bytes > (1ull << kMaxBoShift)) return Result::Argument;
    if (align_log2 < kMinAlignLog2 || align_log2 > kMaxAlignLog2) return Result::Argument;
    return Result::Ok;
}

Result A650BoArena::ValidateImport(UINT64 address, BYTES bytes)
{
    if (!address || !bytes) return Result::Argument;
    if ((address | (UINT64)bytes) & (kPageSize - 1)) return Result::Argument;
    if (bytes > (1ull << kMaxBoShift)) return Result::Argument;
    if (address > ~0ull - (UINT64)bytes) return Result::Argument;
    return Result::Ok;
}

Result A650BoArena::Alloc(BYTES size, UINT32 align_log2, BOOL contiguous, UINT64 *handle,
                          const VOID *owner, int pid, BOOL write_combined)
{
    /* v110：`contiguous` 不再决定背衬 —— 用户 BO 一律 System（vm_object 持有页，
     * 进程被 Jetsam 打死也不会留下指着裸物理页的 PTE）；需要内核 VA 的内部缓冲
     * 走 AllocMapped 的 Contig。参数保留是为了调用点/ABI 兼容。 */
    (void)contiguous;
    if (!smmu_ || !handle) return Result::Argument;
    /* 参数校验只有一个入口（ValidateAlloc），host 测试与设备路径走同一条判据。 */
    const Result valid = ValidateAlloc(size, align_log2);
    if (valid != Result::Ok) return valid;

    /* C4（crash-path-audit）：先把"用户映射已消失"的孤立 BO 回收掉，再找空槽。
     * 没有这一步，`ReleaseAllFor` 标记的 orphaned 条目永远不会被释放（Turnip 的
     * never_unmap 让映射长期存活，但进程退出后映射会被拆掉），槽位最终耗尽。 */
    (void)ReapOrphans();

    /* ★ 字节数**原样**使用，绝不向上圆整：客户端请求 0x5000 就分配 0x5000。
     * R1 根因：这里原来按 0x4000 粒度圆整，把 Turnip 的 0x5000 静默变成 0x8000，
     * 而它的 VA 树只切走 0x5000，于是下一笔 BO 必然撞出 overlap=0x3000（fl34）。 */
    const UINT64 bytes = (UINT64)size;

#ifdef DAGU_GPU_KERNEL
    /* ---- 第一段：**锁外**把可能阻塞的东西全做掉 ----
     * bmd 分配 / prepare() / 逐页取物理段全都会睡眠，放进临界区就是拿着锁睡。
     * 所以先建一个“未登记的临时 Entry”，再进锁找槽。 */
    Entry tmp{};
    const Result built = BuildOwned(bytes, align_log2, write_combined,
                                    Entry::Backing::System, 1ull << output_bits_, &tmp);
    if (built != Result::Ok) return built;

    /* ---- 第二段：持锁装槽（纯元数据）---- */
    UINT64 h = 0;
    const Result inserted = InsertEntry(&tmp, owner, pid, &h);
    if (inserted != Result::Ok) {
        /* 槽满：在锁外把刚建的描述符/段表还回去（锁内绝不碰 IOKit）。 */
        (void)ReleaseEntryDescriptor(&tmp);
        FreeExtents(&tmp);
        LOG_ERROR(TAG_GPU, GPU_BO, "alloc refused: all %u slots are in use (live=%u)\n",
                  kMaxBo, (UINT32)live_);
        return inserted;
    }
    *handle = h;
    LOG_VERBOSE(TAG_GPU, GPU_BO,
                "alloc handle=0x%llx pa=0x%llx bytes=0x%llx backing=system wc=%u extents=%u "
                "owner=%p pid=%d live=%u\n",
                (unsigned long long)h, (unsigned long long)tmp.pa, (unsigned long long)bytes,
                write_combined ? 1u : 0u, tmp.extent_count, owner, pid, (UINT32)live_);
    return Result::Ok;
#else
    (void)owner;
    (void)pid;
    (void)write_combined;
    (void)bytes;
    return Result::Unsupported;   /* host 构建不分配物理内存 */
#endif
}

/* 锁内把 `src` 装进一个空槽（纯元数据）+ 生成 handle。槽满返回 MemoryFailed，
 * 由调用方在**锁外**释放 `src` 里已建好的 descriptor/段表。
 * slot 查找是 O(kMaxBo)（2048 次指针比较），Alloc 不在热路径上，不值得再维护空闲链。 */
Result A650BoArena::InsertEntry(Entry *src, const VOID *owner, int pid, UINT64 *outHandle)
{
    if (!src || !outHandle) return Result::Argument;
    UINT64 h = 0;
    BOOL full = false;
    LockAcquire();
    UINT32 slot = kMaxBo;
    for (UINT32 i = 0; i < kMaxBo; i++) {
        if (!entries_[i].handle) { slot = i; break; }
    }
    if (slot == kMaxBo) {
        full = true;
    } else {
        if (!generations_[slot]) generations_[slot] = 1;
        h = MakeHandle(slot, generations_[slot]);
        Entry &e = entries_[slot];
        e = *src;                 /* descriptor/extents 的所有权转移给槽位 */
        e.handle       = h;
        /* 导入 BO 不分配 cpuToken（禁止 BoCpuMap，避免把调用方自己的页再映一遍）。 */
        e.token        = e.imported ? 0 : (slot + 1);
        e.iova         = 0;                /* 未映射：等客户端的 BoMap */
        e.owner_client = owner;            /* F2：归属在分配时就定下，客户端无法改写 */
        e.owner_pid    = pid;              /* 仅日志诊断 */
        e.busy         = false;
        e.pending_iova = 0;                /* 未映射、也不在 Map 中：没有在途区间 */
        e.maint_pins   = 0;                /* 新槽位：没有任何在途的 cache 维护租借 */
        /* v116：新 BO 没有"上次刷过"的历史（第一次必须老老实实刷），也没有代际。
         * `e = *src` 之后显式清一遍，不依赖 src 的默认成员初始化 —— 这条路径将来
         * 若改成"复用已填充的 src"，漏清就会让第一帧被 Seed-Skip 误跳过。 */
        e.last_cleaned_cpu_tag = 0;
        e.cleaned_lo_page      = 0;
        e.cleaned_hi_page      = 0;
        e.surface_gen          = 0;
        ++live_;
    }
    LockRelease();
    if (full) return Result::MemoryFailed;
    *outHandle = h;
    return Result::Ok;
}

#ifndef DAGU_GPU_KERNEL
/* host 单测入口（设备构建不编译）：见头文件注释。故意不复用 Alloc —— 它在 host 上
 * 整段是 IOKit 代码，直接返回 Unsupported，测试就没有条目去驱动 Map 的并发判据了。
 * 这里只登记元数据：pa/raw/extents 全 0，不分配任何物理内存，也不假装能当 BO 用
 * 做 IOFree（host 的 Free 本身就不碰 IOKit）。 */
Result A650BoArena::SeedHostTestEntry(BYTES bytes, const VOID *owner, UINT64 *handle,
                                      VOID *descriptor, UINT32 leases)
{
    if (!smmu_ || !handle) return Result::Argument;
    if (ValidateAlloc(bytes, kMinAlignLog2) != Result::Ok) return Result::Argument;
    LockAcquire();
    UINT32 slot = kMaxBo;
    for (UINT32 i = 0; i < kMaxBo; i++) {
        if (!entries_[i].handle) { slot = i; break; }
    }
    if (slot == kMaxBo) { LockRelease(); return Result::MemoryFailed; }
    if (!generations_[slot]) generations_[slot] = 1;
    Entry &e = entries_[slot];
    e = Entry{};
    const UINT64 h = MakeHandle(slot, generations_[slot]);
    e.handle       = h;
    e.token        = slot + 1;   /* 与 Alloc 一致：CPU 映射 token = slot + 1 */
    e.bytes        = bytes;
    e.owner_client = owner;
    /* 见头文件注释：这两个字段只让 host 用例能走到 Lease/Unlease/Free 的真分支。
     * 设备构建不编译本函数，descriptor 的所有权/释放永远由 Alloc/BuildOwned 负责。 */
    e.descriptor   = descriptor;
    e.leases       = leases;
    e.busy         = false;
    e.pending_iova = 0;
    e.maint_pins   = 0;
    /* v116：seed 历史与表面代际显式清 0（`e = Entry{}` 已经做过，这里写出来是为了
     * 让 host 用例能直接假设"刚登记的条目 = 从没刷过、gen=0"）。 */
    e.last_cleaned_cpu_tag = 0;
    e.cleaned_lo_page      = 0;
    e.cleaned_hi_page      = 0;
    e.surface_gen          = 0;
    ++live_;
    LockRelease();
    *handle = h;
    return Result::Ok;
}

/* v116：导入 BO 的 host 替身（见头文件）。只写元数据，`backing` 保持 None —— host 的
 * Free 不碰 IOKit，也不存在要回收的页，所以这个字段只影响日志口径。 */
Result A650BoArena::ScopedSeedForTest(BYTES bytes, const VOID *owner, UINT64 pa,
                                      UINT64 *handle)
{
    if (!smmu_ || !handle) return Result::Argument;
    if (!bytes || (bytes & 0xfffull) || pa == 0) return Result::Argument;
    LockAcquire();
    UINT32 slot = kMaxBo;
    for (UINT32 i = 0; i < kMaxBo; i++) {
        if (!entries_[i].handle) { slot = i; break; }
    }
    if (slot == kMaxBo) { LockRelease(); return Result::MemoryFailed; }
    if (!generations_[slot]) generations_[slot] = 1;
    Entry &e = entries_[slot];
    e = Entry{};
    const UINT64 h = MakeHandle(slot, generations_[slot]);
    e.handle       = h;
    e.token        = 0;          /* 导入 BO 没有 CPU 映射 token（与真机一致） */
    e.bytes        = bytes;
    e.pa           = pa;
    e.imported     = true;       /* Map 的 needs_cache_maint 判据第一项 */
    e.read_only    = false;
    e.descriptor   = nullptr;
    e.owner_client = owner;
    e.busy         = false;
    ++live_;
    LockRelease();
    *handle = h;
    return Result::Ok;
}
#endif

#ifdef DAGU_GPU_KERNEL
namespace {
/* KERN_PROTECTION_FAILURE (2): IOGeneralMemoryDescriptor::prepare() 在调用方页
 * 不可写时返回该值（参考 SM8250 NativeAdrenoMemory.cpp:10）。 */
constexpr IOReturn kProtectionFailure = 2;

IOMemoryDescriptor *ImportAddressRange(mach_vm_address_t address, mach_vm_size_t bytes,
                                       IODirection direction, task_t task)
{
    const IOOptionBits options = static_cast<IOOptionBits>(direction) |
                                 static_cast<IOOptionBits>(kIOMemoryMapperNone);
    IOMemoryDescriptor *range = IOMemoryDescriptor::withAddressRange(
        address, bytes, options | kIOMemoryPersistent, task);
    if (range) return range;
    return IOMemoryDescriptor::withAddressRange(address, bytes, options, task);
}
} // namespace
#endif

Result A650BoArena::ImportTask(void *task, UINT64 address, UINT64 bytes, const VOID *owner,
                               UINT64 *outHandle, int pid,
                               UINT32 *outStage, INT32 *outIoStatus)
{
    auto setDiag = [&](UINT32 stage, INT32 io) {
        if (outStage) *outStage = stage;
        if (outIoStatus) *outIoStatus = io;
    };
    if (outHandle) *outHandle = 0;
    setDiag(10, 0);
    if (!smmu_ || !outHandle || !task) { setDiag(11, 0); return Result::Argument; }
    if (ValidateImport(address, (BYTES)bytes) != Result::Ok) { setDiag(11, 0); return Result::Argument; }

    (void)ReapOrphans();

#ifdef DAGU_GPU_KERNEL
    const UINT64 pa_limit = 1ull << kOutputBits;
    setDiag(14, 0);
    IOMemoryDescriptor *md = ImportAddressRange(
        (mach_vm_address_t)address, (mach_vm_size_t)bytes,
        kIODirectionInOut, static_cast<task_t>(task));
    if (!md) { setDiag(14, kIOReturnNoMemory); return Result::MemoryFailed; }

    setDiag(15, 0);
    bool read_only = false;
    IOReturn status = md->prepare();
    if (status == kProtectionFailure || status == kIOReturnNotWritable) {
        /* 调用方以只读映射的区域（映射文件、只读常量等）无法按读写固定：
         * 回退为 kIODirectionOut（只读固定）并记 read_only，BoMap 时剥离写位。 */
        md->release();
        md = ImportAddressRange(
            (mach_vm_address_t)address, (mach_vm_size_t)bytes,
            kIODirectionOut, static_cast<task_t>(task));
        if (!md) { setDiag(15, kIOReturnNoMemory); return Result::MemoryFailed; }
        status = md->prepare();
        if (status == kIOReturnSuccess) read_only = true;
    }
    if (status != kIOReturnSuccess) {
        md->release();
        setDiag(15, status);
        return Result::MemoryFailed;
    }

    setDiag(16, 0);
    if ((UINT64)md->getLength() != bytes) {
        (void)md->complete();
        md->release();
        setDiag(16, kIOReturnUnsupported);
        return Result::Unsupported;
    }

    setDiag(17, 0);
    /* 逐 4 KiB 取物理段 + 相邻合并：与自有 BO 用**同一条**构建路径（WalkPages），
     * 不再各写一遍合并逻辑。导入页不由本驱动分配，所以这里只建 pin 用的 descriptor。 */
    Entry tmp{};
    const Result walk = WalkPages(md, bytes, pa_limit, &tmp);
    if (walk != Result::Ok) {
        setDiag(18, walk == Result::Argument ? kIOReturnUnsupported : kIOReturnNoMemory);
        FreeExtents(&tmp);
        (void)md->complete();
        md->release();
        return walk;
    }
    tmp.descriptor     = md;                       /* pin 句柄：complete() 负责 unpin */
    tmp.imported       = true;
    tmp.backing        = Entry::Backing::Imported;
    tmp.read_only      = read_only;
    tmp.prepared       = true;
    tmp.write_combined = false;

    setDiag(19, 0);
    UINT64 h = 0;
    const Result inserted = InsertEntry(&tmp, owner, pid, &h);
    if (inserted != Result::Ok) {
        FreeExtents(&tmp);
        (void)md->complete();
        md->release();
        setDiag(19, kIOReturnNoResources);
        return Result::MemoryFailed;
    }
    const UINT32 n = tmp.extent_count;
    const UINT32 live_now = live_;

    *outHandle = h;
    setDiag(19, kIOReturnSuccess);
    LOG_VERBOSE(TAG_GPU, GPU_BO,
                "import handle=0x%llx bytes=0x%llx extents=%u ro=%u owner=%p pid=%d live=%u\n",
                (unsigned long long)h, (unsigned long long)bytes, n, read_only ? 1u : 0u,
                owner, pid, live_now);
    return Result::Ok;
#else
    (void)owner;
    (void)pid;
    setDiag(14, 0);
    return Result::Unsupported;   /* host 构建无 IOKit / vm_map */
#endif
}

#ifdef DAGU_GPU_KERNEL
/* ---- v110：背衬构建（用户 BO = System，内核缓冲 = Contig）-----------------
 * 这里彻底取代了旧的 `IOMallocContiguous` + `IODeviceMemory::map` +
 * `IOMemoryDescriptor::withPhysicalAddress()/withAddressRanges(task=null)` 三件套。
 * 旧组合的病根：物理页归内核 kalloc，用户 PTE 却指着裸物理页；Jetsam Corpse 的
 * `IOMemoryMap::taskDied()` 跳过 unmap → retain 归 1 但 pmap 仍留 PTE → 释放页时
 * `pmap_assert_free` panic（v109 真机 291 s）。现在页由 descriptor 自己（vm_object）
 * 持有，用户映射映的就是那个 vm_object，页不可能先于映射消失。 */

/* 段表只是**布局描述**：没有任何物理内存归它所有（页属于 descriptor 的 vm_object）。
 * 所以这里只还把表本身，v110 起没有 `IOFreeContiguous`。 */
VOID A650BoArena::FreeExtents(Entry *e)
{
    if (!e || !e->extents) return;
    /* IOFree 必须收到与 IOMalloc 相同的字节数（kheap 按原值记账/归还）。 */
    IOFree(e->extents, (vm_size_t)e->extent_bytes);
    e->extents      = nullptr;
    e->extent_count = 0;
    e->extent_bytes = 0;
}

/* 释放 descriptor。`complete()` 失败时**只记日志、绝不 release**：
 * 那说明还有 IOMemoryMap 握着它（页仍可能被映射），把 descriptor 还给 allocator 会
 * 在之后某次 pmap 回收时炸掉。宁可隔离泄漏一块内存 —— 对齐上游
 * NativeAdrenoMemory.cpp:492-495 的 quarantined 处理。返回 true = 已 release。 */
bool A650BoArena::ReleaseEntryDescriptor(Entry *e)
{
    if (!e || !e->descriptor) return false;
    IOMemoryDescriptor *md = reinterpret_cast<IOMemoryDescriptor *>(e->descriptor);
    if (e->prepared) {
        const IOReturn st = md->complete();
        if (st != kIOReturnSuccess) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                      "free: complete() failed (0x%x), descriptor quarantined (leaked on purpose, "
                      "a live mapping still holds its pages)\n", (UINT32)st);
            return false;
        }
        e->prepared = false;
    }
    md->release();
    e->descriptor = nullptr;
    return true;
}

/* 逐 4 KiB 取物理地址 → BuildSpans 合并成段表 → 落进 e。
 * 每条 `getPhysicalSegment` 的结果都要过三道校验（pa 非 0 / 4 KiB 对齐 / 页完整落在
 * paLimit 之内）：prepare() 成功不代表每页都可翻译，System 背衬的页是按需 wire 的。 */
Result A650BoArena::WalkPages(IOMemoryDescriptor *md, BYTES bytes, UINT64 pa_limit, Entry *e)
{
    if (!md || !e || !bytes || ((UINT64)bytes & (kPageSize - 1))) return Result::Argument;
    if (pa_limit <= (UINT64)kPageSize) return Result::Argument;
    const UINT32 pages = (UINT32)((UINT64)bytes / kPageSize);
    if (!pages) return Result::Argument;
    /* 0x10：一个 BO 的"逐页取 PA + 合并段表"耗时（arg0 = 页数）。大 BO（4000 页）
     * 这里是 Alloc/Import 的主要成本，FlameGraph 上要能直接看到它。 */
    TRACE_SPAN_BEGIN(tWalk);

    const UINT32 pas_bytes = pages * (UINT32)sizeof(UINT64);
    UINT64 *pas = reinterpret_cast<UINT64 *>(IOMalloc((vm_size_t)pas_bytes));
    if (!pas) {
        LOG_ERROR(TAG_GPU, GPU_BO, "bo spans: page table IOMalloc(0x%x) failed\n", pas_bytes);
        TRACE_SPAN_END(tWalk, TAG_GPU, GPU_BO, 0x10u, 0u);
        return Result::MemoryFailed;
    }
    Result r = Result::Ok;
    for (UINT32 i = 0; i < pages; i++) {
        IOByteCount segLen = 0;
        const addr64_t physical = md->getPhysicalSegment((IOByteCount)((UINT64)i * kPageSize),
                                                        &segLen, kIOMemoryMapperNone);
        /* pa==0：这页还没 wire；非 4 KiB 对齐：描述符不是页对齐的；segLen 不足一页：
         * 段在中途断开；pa+segLen 越界：物理地址超出 SMMU 叶子的位宽。 */
        if (!physical || ((UINT64)physical & (kPageSize - 1)) || segLen < kPageSize ||
            (UINT64)physical > pa_limit - (UINT64)kPageSize ||
            (UINT64)segLen > pa_limit - (UINT64)physical) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                      "bo span bad phys: page=%u pa=0x%llx segLen=0x%llx limit=0x%llx\n",
                      i, (unsigned long long)physical, (unsigned long long)segLen,
                      (unsigned long long)pa_limit);
            r = Result::Unsupported;
            break;
        }
        pas[i] = (UINT64)physical;
    }

    /* v111：**两遍**构建段表。
     *   第一遍 `out == nullptr` 只校验 + 数出合并后的**实际**段数 runs；
     *   第二遍按 runs **精确**分配段表再写一遍。
     * 旧实现固定按 cap = min(pages, kMaxExtents) 预留：kMaxExtents 提到 65536 后，
     * 每个多段 BO 都要 1 MiB 的核堆（65536 × sizeof(Extent)=16），而真机上绝大多数
     * BO 只有几段、全屏帧缓冲也不过 4000 段。精确分配把这段浪费彻底去掉：
     *   - runs == 1（连续 / 只 1 段）→ 连临时 Extent[] 都不分配，直接 pa+bytes 快路径；
     *   - runs > 1 → 分配 runs × sizeof(Extent)，写入 n（并且断言 n == runs：两遍
     *     走的是同一个 BuildSpans，出现不一致只可能是将来有人把判据拆成两份，绝不放行）。 */
    const UINT64 first_pa = pas[0];
    Extent *ext         = nullptr;
    UINT32 n            = 0;
    UINT32 runs         = 0;
    UINT32 table_bytes  = 0;
    bool   alloc_failed = false;
    const UINT32 cap = pages < kMaxExtents ? pages : kMaxExtents;
    if (r == Result::Ok) r = BuildSpans(pas, pages, pa_limit, nullptr, cap, &runs);
    if (r == Result::Ok && runs > 1) {
        table_bytes = runs * (UINT32)sizeof(Extent);
        ext = reinterpret_cast<Extent *>(IOMalloc((vm_size_t)table_bytes));
        if (!ext) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                      "bo spans: extent table IOMalloc(0x%x for %u runs) failed\n",
                      table_bytes, runs);
            alloc_failed = true;
            r = Result::MemoryFailed;
            table_bytes = 0;
        } else {
            r = BuildSpans(pas, pages, pa_limit, ext, runs, &n);
            if (r != Result::Ok || n != runs) {
                if (r == Result::Ok) r = Result::Unsupported;
                IOFree(ext, (vm_size_t)table_bytes);
                ext = nullptr;
                table_bytes = 0;
            }
        }
    }
    IOFree(pas, (vm_size_t)pas_bytes);
    if (r != Result::Ok) {
        if (r == Result::MemoryFailed && !alloc_failed) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                      "bo spans: %u pages fragment into more than kMaxExtents=%u runs\n",
                      pages, kMaxExtents);
        }
        TRACE_SPAN_END(tWalk, TAG_GPU, GPU_BO, 0x10u, 0u);
        return r;
    }

    e->bytes        = bytes;
    e->pa           = ext ? ext[0].pa : first_pa;
    e->extents      = ext;
    e->extent_count = ext ? n : 0;
    e->extent_bytes = ext ? table_bytes : 0;
    TRACE_SPAN_END(tWalk, TAG_GPU, GPU_BO, 0x10u, (UINT64)(ext ? n : 1u));
    return Result::Ok;
}

/* 建背衬 + 解析段表 + 首次缓存维护。**全部在锁外调用**（prepare/wire 会睡眠）。
 * 失败时它负责把建到一半的东西全部还掉，`e` 只在完全成功时被写入。 */
Result A650BoArena::BuildOwned(BYTES bytes, UINT32 align_log2, BOOL write_combined,
                               Entry::Backing backing, UINT64 pa_limit, Entry *e)
{
    if (!e || !bytes) return Result::Argument;
    (void)align_log2;   /* 物理对齐由掩码（pa_limit）与页粒度决定，不需要额外的 2^n 对齐 */

    IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) |
                           static_cast<IOOptionBits>(kIOMemoryMapperNone);
    IOBufferMemoryDescriptor *bmd = nullptr;
    void *cpu = nullptr;
    if (backing == Entry::Backing::Contig) {
        /* 内核要直接读写这块内存（自检/inner buffer）：必须落在 paLimit 之下且物理连续，
         * 内核 VA 直接取 getBytesNoCopy()（**不再** IODeviceMemory::map 造第二个映射）。 */
        options |= static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
        bmd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, options, (vm_size_t)bytes,
            (pa_limit - 1ull) & ~(UINT64)(kPageSize - 1));
    } else if (backing == Entry::Backing::System) {
        /* 用户 BO：页来自 VM（按需 fault-in、自动零填充）。不映射内核 VA ⇒ 没有
         * "<4 GiB 低端内存"限制，也没有 163 ms 的连续扫盘（上游 NativeAdrenoMemory.cpp
         * :220-253 的 systemDescriptor 就是这条路径）。 */
        options |= static_cast<IOOptionBits>(kIOMemoryPageable);
        if (write_combined) options |= static_cast<IOOptionBits>(kIOMapWriteCombineCache);
        bmd = IOBufferMemoryDescriptor::inTaskWithOptions(nullptr, options, (vm_size_t)bytes,
                                                          (vm_size_t)kPageSize);
    } else {
        return Result::Argument;
    }
    if (!bmd) {
        LOG_ERROR(TAG_GPU, GPU_BO, "bo backing alloc failed: bytes=0x%llx backing=%u wc=%u\n",
                  (unsigned long long)bytes, (UINT32)backing, write_combined ? 1u : 0u);
        return Result::MemoryFailed;
    }
    if ((UINT64)bmd->getLength() != (UINT64)bytes) {
        bmd->release();
        LOG_ERROR(TAG_GPU, GPU_BO, "bo backing length mismatch: got=0x%llx want=0x%llx\n",
                  (unsigned long long)bmd->getLength(), (unsigned long long)bytes);
        return Result::Unsupported;
    }
    const IOReturn st = bmd->prepare();
    if (st != kIOReturnSuccess) {
        bmd->release();
        LOG_ERROR(TAG_GPU, GPU_BO, "bo backing prepare failed: 0x%x bytes=0x%llx backing=%u\n",
                  (UINT32)st, (unsigned long long)bytes, (UINT32)backing);
        return Result::MemoryFailed;
    }
    if (backing == Entry::Backing::Contig) {
        cpu = bmd->getBytesNoCopy();
        if (!cpu || ((uintptr_t)cpu & (uintptr_t)(kPageSize - 1))) {
            LOG_ERROR(TAG_GPU, GPU_BO, "bo contig backing has no kernel VA (cpu=%p)\n", cpu);
            (void)bmd->complete();
            bmd->release();
            return Result::Unsupported;
        }
    }

    Entry tmp{};
    const Result walk = WalkPages(bmd, bytes, pa_limit, &tmp);
    if (walk != Result::Ok) {
        FreeExtents(&tmp);
        (void)bmd->complete();
        bmd->release();
        return walk;
    }

    /* 首次缓存维护。System 背衬的页可能带着上一任所有者的脏 D-cache 行（驱逐时会覆盖
     * 我们的写入），必须清到 PoC；write-combined 的页不进 D-cache，跳过。
     * Contig 的内核 VA 可写：先清零，再按段 dc civac。 */
    if (backing == Entry::Backing::Contig) {
        bzero(cpu, (size_t)bytes);
        MaintainSpans(tmp.extents, tmp.extent_count, tmp.pa, tmp.bytes);
    } else if (!write_combined) {
        if (tmp.extents && tmp.extent_count) {
            for (UINT32 i = 0; i < tmp.extent_count; i++) {
                flush_dcache64((addr64_t)tmp.extents[i].pa, (unsigned)tmp.extents[i].bytes, 1);
            }
        } else {
            flush_dcache64((addr64_t)tmp.pa, (unsigned)bytes, 1);
        }
    }

    tmp.descriptor     = bmd;      /* owning descriptor：用户映射直接拿到它 */
    tmp.prepared       = true;
    tmp.backing        = backing;
    tmp.write_combined = write_combined != 0;
    *e = tmp;
    return Result::Ok;
}

Result A650BoArena::MapExtents(const Extent *segs, UINT32 count, UINT64 iova,
                               UINT32 writeback, UINT32 shareability, UINT32 vm_id)
{
    if (!segs || !count) return Result::Argument;
    /* P0：**一次性**交给 `MapExtentsVm`（后端把 N 段放进同一个临界区、只发一次
     * 必要 TLBI，失败时整段回滚），不再每段一次 MapUnprivAttrsVm（每段一次加锁 +
     * 一次 TLBI）。段在 IOVA 上紧邻，语义与旧逐段循环完全一致。
     *
     * 栈红线（XNU 内核栈 16 KiB）：SmmuExtent 16 B/段，≤ 64 段（1 KiB）走栈；
     * 更碎的多段 BO 用**一次** IOMalloc —— 绝不在这里开 SmmuExtent[65536]（那会是
     * 1 MiB 的栈帧，直接顶穿内核栈）。 */
    constexpr UINT32 kStackExtents = 64;      /* 64 × 16 B = 1 KiB，正好压在红线内 */
    SmmuExtent on_stack[kStackExtents];
    SmmuExtent *map = on_stack;
    if (count > kStackExtents) {
        const vm_size_t map_bytes = (vm_size_t)count * sizeof(SmmuExtent);
        map = reinterpret_cast<SmmuExtent *>(IOMalloc(map_bytes));
        if (!map) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                      "map refused (extent batch OOM): vm=%u iova=0x%llx extents=%u bytes=0x%llx\n",
                      vm_id, (unsigned long long)iova, count,
                      (unsigned long long)((vm_size_t)count * sizeof(SmmuExtent)));
            return Result::MemoryFailed;
        }
    }
    UINT64 total = 0;
    for (UINT32 i = 0; i < count; i++) {
        map[i].pa    = segs[i].pa;
        map[i].bytes = segs[i].bytes;
        total += segs[i].bytes;
    }
    TRACE_SPAN_BEGIN(tMapExt);
    const Result r = smmu_->MapExtentsVm(vm_id, iova, map, count, writeback, shareability);
    TRACE_SPAN_END(tMapExt, TAG_GPU, GPU_BO, 0x13u, (UINT64)count);
    if (map != on_stack) IOFree(map, (vm_size_t)count * sizeof(SmmuExtent));
    if (r != Result::Ok) {
        /* 契约（include/GpuSmmu.h）：MapExtentsVm 失败时**不留下任何叶子** ——
         * 已经建好的 [iova, iova+off) 与失败段自身都由后端撤销（C3 的页表级 UAF
         * 根因），所以这里不再补一次 UnmapVm。 */
        LOG_ERROR(TAG_GPU, GPU_BO,
                  "map refused by smmu (r=%d, batched): vm=%u iova=0x%llx extents=%u "
                  "bytes=0x%llx (rolled back by backend)\n",
                  (int)r, vm_id, (unsigned long long)iova, count,
                  (unsigned long long)total);
    }
    return r;
}
#endif   /* DAGU_GPU_KERNEL */

Result A650BoArena::AllocMapped(BYTES bytes, UINT64 *handle, UINT64 *iova)
{
    if (!bytes || !handle || !iova) return Result::Argument;
    UINT64 h = 0;
#ifndef DAGU_GPU_KERNEL
    (void)h;
    return Result::Unsupported;   /* host 构建无 IOKit 分配器 */
#else
    if (!smmu_) return Result::Argument;
    if (ValidateAlloc(bytes, 12) != Result::Ok) return Result::Argument;
    /* 内部缓冲必须能在内核里直接读写（icache / ring / 自检输出）：Contig 背衬，
     * 内核 VA 取自 getBytesNoCopy()，与用户态映射共用同一份 descriptor。 */
    Entry tmp{};
    Result r = BuildOwned(bytes, 12, false, Entry::Backing::Contig, 1ull << output_bits_, &tmp);
    if (r != Result::Ok) return r;
    const Result inserted = InsertEntry(&tmp, nullptr, 0, &h);   /* owner=nullptr：内核内部缓冲 */
    if (inserted != Result::Ok) {
        (void)ReleaseEntryDescriptor(&tmp);
        FreeExtents(&tmp);
        return inserted;
    }
    BYTES mapped_bytes = 0;
    if (Lookup(h, nullptr, &mapped_bytes) != Result::Ok) { (void)Free(h); return Result::MemoryFailed; }
    if (next_kernel_iova_ < WindowStart() + mapped_bytes) { (void)Free(h); return Result::MemoryFailed; }
    const UINT64 va = next_kernel_iova_ - mapped_bytes;
    r = Map(h, va, 3, 0, 3);
    if (r != Result::Ok) { (void)Free(h); return r; }
    next_kernel_iova_ = va;
    *handle = h;
    *iova = va;
    return Result::Ok;
#endif
}

/* F2：token 反查**必须**带归属。token = slot + 1（1..128 可枚举），旧实现不带 owner
 * 就返回 handle，等于任何连接都能把别人 BO 的物理页用 IOConnectMapMemory64 映进来
 * （clientMemoryForType 是内核替用户态建映射，不受我们的方法分派约束）。 */
Result A650BoArena::HandleForToken(UINT32 token, UINT64 *handle, const VOID *owner)
{
    if (!token || !handle) return Result::Argument;
    UINT64 found = 0;
    const VOID *found_owner = nullptr;
    LockAcquire();
    for (UINT32 i = 0; i < kMaxBo; i++) {
        if (entries_[i].token != token || entries_[i].handle == 0) continue;
        if (OwnedByLocked(entries_[i], owner)) found = entries_[i].handle;
        found_owner = entries_[i].owner_client;
        break;
    }
    LockRelease();
    if (!found) {
        if (found_owner) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                        "token %u belongs to another connection (owner=%p caller=%p): refused\n",
                        token, found_owner, owner);
        }
        return Result::Argument;
    }
    *handle = found;
    return Result::Ok;
}

/* 每个拒绝分支都留一条带字段的日志：设备创建阶段这里失败一次，客户端会静默放弃,
 * 没有日志就只能看天（第一次真机就是只回了一个 BadArgument）。
 * 注意：宏只在**锁外**使用（日志会拿 console 锁，不能在本类的临界区里调）。 */
#define DAGU_MAP_REFUSE(why)                                                                     \
    do {                                                                                         \
        LOG_ERROR(TAG_GPU, GPU_BO,                                                               \
                    "map refused (%s): handle=0x%llx iova=0x%llx perms=%u wb=%u share=%u "       \
                    "bytes=0x%llx window=[0x%llx,0x%llx)\n",                                    \
                    why, (unsigned long long)handle, (unsigned long long)iova, permissions,       \
                    writeback, shareability,                                                     \
                    (unsigned long long)bo_bytes_for_log,                                        \
                    (unsigned long long)WindowStart(),                                           \
                    (unsigned long long)(WindowStart() + WindowBytes()));                         \
        return Result::Argument;                                                                 \
    } while (0)

/* ---- F3：两段式 Map ----
 * 锁内：校验句柄/归属/窗口/重叠，置 busy 占位。
 * 锁外：调 smmu_->MapUnprivAttrs（会做 MMIO，并且自己带锁）。
 * 锁内：回写 iova 或撤销 busy（失败时锁外不需要回滚：SMMU 侧已在内部回滚）。
 *
 * 为什么必须有 busy：重叠检查读的是 entries_[i].iova，而 iova 要等 SMMU 映射成功
 * 才写回。两个线程同时 map 同一区间时，第二个线程在第一个还没写回 iova 之前看到
 * 的是"空区间"，于是两张 BO 的 PTE 互相覆盖。busy 把这段空窗填上。
 * 光有 busy 不够：那个中间态的区间**起点**必须另存 —— 就是 `pending_iova`。
 * 旧实现用“当前请求的 iova”去顶替忙态兄弟的起点，使重叠判据退化成恒真式
 * （`iova < iova + other_bytes` 永远成立），任何并发 Map 都被拒（真机 xstat=0xb）。 */
Result A650BoArena::Map(UINT64 handle, UINT64 iova, UINT32 permissions, UINT32 writeback,
                        UINT32 shareability, const VOID *owner,
                        UINT64 window_iova, BYTES window_bytes, UINT32 vm_id)
{
    UINT64 bo_bytes_for_log = 0;
    if (!smmu_) DAGU_MAP_REFUSE("no smmu");
    if (!handle) DAGU_MAP_REFUSE("zero handle");
    if (!(permissions & 1u)) DAGU_MAP_REFUSE("not readable");
    if ((iova & (kPageSize - 1)) || !iova) DAGU_MAP_REFUSE("iova misaligned or zero");
    /* 官方只定义 0/1 与 2/3；其它值视为错误，不静默取默认。 */
    if (writeback > 1 || shareability < 2 || shareability > 3) DAGU_MAP_REFUSE("bad attribute");

    BYTES bo_bytes = 0;
    [[maybe_unused]] BOOL extented = false;
    UINT64 map_pa = 0;
#ifdef DAGU_GPU_KERNEL
    /* 慢路径要逐段映射：把段表**拷一份**到锁外（段表只在 Free 时释放，这里是为了
     * 不把 entries_ 里的指针带出临界区）。最多 kMaxExtents 段，栈上放不下，
     * 走 4 KiB 的 kmem 分配（可能睡眠 ⇒ 必须在锁内判断前就无法预知……所以只在
     * “确实是多段”时才分配，且仍在锁内之前做）。 */
    Extent segs_local[8];
    Extent *segs = nullptr;
    UINT32 seg_count = 0;
#endif
    /* ---- 第一段：锁内校验 + 占位 ---- */
    LockAcquire();
    Entry *ep = SlotLocked(handle);
    if (!ep) { LockRelease(); DAGU_MAP_REFUSE("unknown handle"); }
    Entry &me = *ep;
    bo_bytes = me.bytes;
    bo_bytes_for_log = bo_bytes;
    if (!OwnedByLocked(me, owner)) {
        const VOID *holder = me.owner_client;
        LockRelease();
        LOG_ERROR(TAG_GPU, GPU_BO,
                    "map refused (F2: handle=0x%llx belongs to another connection owner=%p caller=%p)\n",
                    (unsigned long long)handle, holder, owner);
        return Result::Argument;
    }
    if (me.busy) { LockRelease(); DAGU_MAP_REFUSE("concurrent map in flight"); }
    if (me.iova) {
        const UINT64 at = me.iova;
        LockRelease();
        LOG_ERROR(TAG_GPU, GPU_BO, "map refused (already mapped at 0x%llx): handle=0x%llx "
                    "requested iova=0x%llx\n", (unsigned long long)at,
                    (unsigned long long)handle, (unsigned long long)iova);
        return Result::Argument;
    }
    /* 窗口用减法比较：iova 也是客户端给的 u64，`iova + bo_bytes` 会回绕
     * （例如 iova = 0xFFFFFFFFFFFFF000），回绕后仍可能"落在窗口内"，于是
     * 垃圾地址进了 MapUnpriv，建出一片乱页表（页表池 DoS）。减法不回绕。 */
    if (!window_bytes || iova < window_iova) { LockRelease(); DAGU_MAP_REFUSE("outside va window"); }
    {
        const UINT64 window_offset = iova - window_iova;
        if (window_offset >= window_bytes || bo_bytes > window_bytes - window_offset) {
            LockRelease();
            DAGU_MAP_REFUSE("outside va window");
        }
    }
    /* 给定 BO 内偏移，取它对应的物理页地址（快路径 pa+off，慢路径走段表）。 */
    auto PaAt = [](const Entry &e, UINT64 off, UINT64 *pa) -> bool {
        if (off >= e.bytes) return false;
        if (!e.extents || !e.extent_count) { *pa = e.pa + off; return true; }
        UINT64 base = 0;
        for (UINT32 k = 0; k < e.extent_count; ++k) {
            const UINT64 eb = e.extents[k].bytes;
            if (off < base + eb) { *pa = e.extents[k].pa + (off - base); return true; }
            base += eb;
        }
        return false;
    };

    /* C6（crash-path-audit 首次真机证据）：两笔 BO 的 iova 区间在屏幕上出现重叠
     * （[0x70800000,+0x8000) 与 [0x70805000,+0x20000) 重叠 0x3000）。PTE 写入是直接
     * 覆写，重叠会让后者的 PTE 覆盖前者，前者随后 Free 时又清掉后者的 PTE。
     * 这里做**重叠拒绝**：任一已映射（或正在映射，busy）的 BO 与请求区间相交即拒绝。
     *
     * 忙态条目必须读它**自己**的 `pending_iova`，绝不能读本次请求的 `iova`：
     * 后者会让判据对任何请求恒真（`iova < iova + other_bytes` 永远成立），把地址
     * 毫不相干的并发 Map 也拒成 BadArgument（真机 backboardd/SIGSEGV xstat=0xb）。
     * 这不会回绕：`iova` 刚被上面的减法校验过；忙态条目的 `pending_iova` 走的是同一套
     * 校验（窗口 + bo_bytes），已映射条目的 `iova + bytes` 在它自己 Map 时也同样校验过。
     * 仍然留一道防御：条目被写坏到 `other + bytes` 溢出时跳过它，不让判据恒真/恒假。 */
    {
        const UINT64 req_end = iova + bo_bytes;         /* 上面已用减法校验过，不会回绕 */
        for (UINT32 i = 0; i < kMaxBo; i++) {
            const Entry &other_e = entries_[i];
            if (&other_e == &me || (!other_e.handle)) continue;
            /* GAP-22 Phase 2：不同 VM 是完全独立的地址空间（每连接独享完整 2 GiB
             * VA），同一个 iova 在不同 VM 里各映射各的是**正常且必须放行**的形态。
             * 只和同一 VM 的条目比，否则第二个进程一 BoMap(0x80000000) 就会被拒，
             * 13 槽切窗时代的多客户端在这条判据下根本跑不起来。 */
            if (other_e.vm_id != vm_id) continue;
            /* 忙态（正在 Map）读它的目标起点，否则读已提交的 iova。
             * 不再按 owner 过滤：VA 空间是全设备共享的一张页表，别人连接的忙态
             * 照样可能撞上这次请求。旧代码对“别人的忙态”直接跳过（other = 0），
             * 那是一处漏判。（Phase 2 之后这句话的范围收窄为"同一 VM 内"，
             * 因为不同 VM 不共享页表。） */
            const UINT64 other = (other_e.busy && other_e.pending_iova) ? other_e.pending_iova
                                                                       : other_e.iova;
            if (!other) continue;
            if (other_e.bytes > ~0ull - other) continue;   /* 记账损坏：跳过，不让判据溢出 */
            const UINT64 other_end = other + other_e.bytes;
            if (iova < other_end && other < req_end) {
                /* 拒绝，并且**永远**拒绝。
                 *
                 * 2026-12-04 专家审计（tu_knl_darwin.cc 全文）给出的判据：
                 *   ① Turnip 的 VA 树只从"洞内部"取地址（:639 低配 / :635 高配 / :656 alloc_at），
                 *      树自洽时**不可能**返回落在已分配区间内的地址；
                 *   ② 全后端没有 iova suballoc 实现，BoMap 只有 :1184 / :1268 两个调用点，
                 *      iova 都不由别的 BO 派生；
                 *   ③ 一旦内核放行（哪怕物理页相同），释放侧仍不安全：Free 是按整笔 BO
                 *      `smmu_->Unmap(e.iova, e.bytes)`，父 BO 先释放会把子 BO 重叠的那几页
                 *      一起清掉，而 Turnip 仍认为它已映射 ⇒ GPU 访问未映射页。
                 * 所以"同页放行"（fl30 的临时放宽）已撤回：重叠只能说明**客户端 VA 记账与
                 * 内核不一致**，把它变成可见的失败，是唯一能在真机上定位它的行为。
                 *
                 * 顺带把审计要的字段一次打全：重叠字节数、双方 iova/大小、物理页是否相同
                 * （same_pages 仅作诊断，不参与判定）。 */
                const UINT64 lo = iova > other ? iova : other;
                const UINT64 hi = req_end < other_end ? req_end : other_end;
                bool same_pages = true;
                for (UINT64 at = lo; same_pages && at < hi; at += 4096) {
                    UINT64 pa_old = 0, pa_new = 0;
                    if (!PaAt(other_e, at - other, &pa_old) || !PaAt(me, at - iova, &pa_new) ||
                        pa_old != pa_new) {
                        same_pages = false;
                    }
                }
                LockRelease();
                LOG_ERROR(TAG_GPU, GPU_BO,
                            "map refused (overlaps BO handle=0x%llx: [0x%llx,+0x%llx) vs requested "
                            "[0x%llx,+0x%llx); overlap=0x%llx bytes, same_pages=%u, other_%s=%u)\n",
                            (unsigned long long)other_e.handle,
                            (unsigned long long)other, (unsigned long long)other_e.bytes,
                            (unsigned long long)iova, (unsigned long long)bo_bytes,
                            (unsigned long long)(hi - lo), same_pages ? 1u : 0u,
                            other_e.busy ? "busy" : "mapped",
                            other_e.busy ? (unsigned)1 : (unsigned)0);
                return Result::Argument;
            }
        }
    }
    /* 登记属性并占位（**所有**拒绝分支都已在上面返回，这里之后必须走到收尾）。
     * `pending_iova` 与 `busy` 必须**同一处**置位：重叠检查靠它看这段在途区间，
     * 否则中间态的区间起点就丢了（旧实现只能拿本次请求的 iova 顶替 ⇒ 恒真误拒）。 */
    const bool needs_maint = me.imported && !me.read_only && ((permissions & 2u) != 0) && (writeback == 0);
    me.busy              = true;
    me.pending_iova      = iova;
    me.vm_id             = vm_id;   /* Unmap/Free 必须按同一 VM 拆表 */
    me.writeback         = writeback;
    me.shareability      = shareability;
    me.needs_cache_maint = needs_maint;
    map_pa               = me.pa;
    extented             = (me.extent_count > 1);
#ifdef DAGU_GPU_KERNEL
    if (extented && me.extents) {
        seg_count = me.extent_count;
        segs = (seg_count <= sizeof(segs_local) / sizeof(segs_local[0]))
                   ? segs_local
                   : reinterpret_cast<Extent *>(IOMalloc((vm_size_t)(seg_count * sizeof(Extent))));
        if (segs) {
            for (UINT32 k = 0; k < seg_count; k++) segs[k] = me.extents[k];
        } else {
            /* 拷不出来就退回“当整体映射”：宁可少一段日志，也不能带悬空指针出锁。 */
            seg_count = 0;
        }
    }
#endif
    LockRelease();

    /* ---- 第二段：锁外清刷非一致可写导入 BO + 做 SMMU 映射（GAP-10：叶子带 wb/share）---- */
    Result r = Result::Ok;
#ifdef DAGU_GPU_KERNEL
    /* 可写非一致导入 BO（如 scanout IOSurface）：在 GPU 见到映射前先 dc civac 清刷 CPU
     * 残留脏零/脏行到 DRAM，防止后续 CPU 缓存行逐出覆盖 GPU 写入。 */
    if (needs_maint) {
        if (extented) {
            if (segs) MaintainSpans(segs, seg_count, 0, 0);
        } else {
            MaintainSpans(nullptr, 0, map_pa, bo_bytes);
        }
    }
    /* GAP-09 / BoImport：多段 BO 逐段映射（段内一次 MapUnprivAttrs，它自己按页写 PTE）；
     * 快路径与单段 BO 仍然是一次调用。若多段拷贝失败（OOM），必须直接报错，
     * 绝不能退回按 me.pa 线性映射（会把错误的物理页映进 GPU）。 */
    if (extented) {
        if (segs) {
            /* 用锁外的段副本映射：**绝不**把 entries_ 里的指针带出去（那会在 SMMU
             * 锁内读 arena 元数据，与 Free 的 arena→SMMU 顺序形成反向锁）。 */
            r = MapExtents(segs, seg_count, iova, writeback, shareability, vm_id);
        } else {
            LOG_ERROR(TAG_GPU, GPU_BO,
                        "map refused (extent copy OOM): handle=0x%llx extents=%u\n",
                        (unsigned long long)handle, seg_count);
            r = Result::MemoryFailed;
        }
    } else
#endif
    {
        r = smmu_->MapUnprivAttrsVm(vm_id, iova, map_pa, me.bytes, writeback, shareability);
        if (r != Result::Ok) {
            /* 页表映射失败是这条链上最后一次"静默返回"：大 BO 会跨 2 MiB 块，
             * 而页表只预先分配了固定的 L3 槽位（A650SmmuPageTable::kL3Slots）。 */
            LOG_ERROR(TAG_GPU, GPU_BO,
                        "map refused by smmu (r=%d): vm=%u handle=0x%llx iova=0x%llx pa=0x%llx "
                        "bytes=0x%llx wb=%u share=%u\n", (int)r, vm_id,
                        (unsigned long long)handle,
                        (unsigned long long)iova, (unsigned long long)map_pa,
                        (unsigned long long)me.bytes, writeback, shareability);
        }
    }

#ifdef DAGU_GPU_KERNEL
    if (segs && segs != segs_local) IOFree(segs, (vm_size_t)(seg_count * sizeof(Extent)));
#endif
    /* ---- 第三段：锁内回写结果 ----
     * `pending_iova` 与 `busy` 必须**同一处**清除：成功时区间已经落到 iova（之后的
     * 重叠检查读 iova 就够了），失败时这张 BO 回到“未映射”态、区间也不再占用。
     * 漏清会让下一次 Map 的重叠检查把一段已释放的 VA 当成在途区间，把别人误拒。 */
    const UINT32 me_slot = (UINT32)(&me - entries_);
    LockAcquire();
    if (r == Result::Ok) {
        me.iova = iova;
        /* P0：映射成功且需要 cache 维护 ⇒ 登记进 care 索引（AcquireImportedWritesFor
         * 之后只扫这几个槽，不再 O(kMaxBo) 扫全表）。busy 在锁内置位期间 Free 一律
         * 返回 Busy，所以这里 me 一定还是同一个 BO。 */
        if (me.needs_cache_maint) CareAddLocked(me_slot);
    } else {
        me.needs_cache_maint = false;
        CareRemoveLocked(me_slot);   /* 失败即"未映射"：不在册，免得被 0x11 刷到 */
        me.vm_id = kKernelVm;   /* 失败即回到"未映射"，别留着目标 VM 记错 */
    }
    me.busy         = false;
    me.pending_iova = 0;
    const UINT32 extents = me.extent_count;
    const UINT64 bytes_now = me.bytes;
    const UINT64 pa_now = me.pa;
    LockRelease();

    if (r != Result::Ok) return r;
    if (extents > 1) {
        LOG_VERBOSE(TAG_GPU, GPU_BO,
                    "map handle=0x%llx bytes=0x%llx extents=%u iova=0x%llx wb=%u share=%u\n",
                    (unsigned long long)handle, (unsigned long long)bytes_now,
                    extents, (unsigned long long)iova, writeback, shareability);
    } else {
        LOG_VERBOSE(TAG_GPU, GPU_BO,
                    "map handle=0x%llx iova=0x%llx bytes=0x%llx blank=0x%x wb=%u share=%u leaf=0x%llx\n",
                    (unsigned long long)handle, (unsigned long long)iova,
                    (unsigned long long)bytes_now, (unsigned)(pa_now & 0xfffull),
                    writeback, shareability,
                    (unsigned long long)A650SmmuPageTable::LeafUnprivFor(writeback, shareability));
    }
    return Result::Ok;
}

Result A650BoArena::Unmap(UINT64 handle, const VOID *owner)
{
    if (!smmu_ || !handle) return Result::Argument;
    TRACE_SPAN_BEGIN(tUnmap);
    /* 两段式：锁内校验并把 iova 摘出来（同时清零，防止另一个线程在 SMMU 还没
     * 解除映射时把它当成“已解除”并复用该区间），锁外才调 smmu_->Unmap。
     * 注意“清 iova”不等于“区间已空闲”：PTE 也还在，直到锁外那次 Unmap 做完。
     * 所以这段时间必须继续占用区间：iova 置 0，起点挂在 `pending_iova` 上并置
     * `busy`，让并发 Map 的重叠检查把这段 VA 当成已占（否则它会往正在被拆的
     * 页表里建新 PTE，留下一半的假映射）。收尾在锁外 Unmap 完成后统一清。 */
    UINT64 iova = 0;
    BYTES bytes = 0;
    UINT32 vm_id = kKernelVm;
    BOOL mismatch = false;
    BOOL pinned = false;   /* v115b：care 维护正在锁外引用 extents/pinned 页 */
    const VOID *holder = nullptr;
    /* P0：cache 维护的段表快照（**只摘元数据**，不拷段表）。4000 页的全屏帧缓冲在
     * 锁内刷 dc civac 会把整个 arena 锁按住几十毫秒；而 `busy` 在**同一把锁里**置位，
     * `Free`/`ReleaseAllFor`/`ReapOrphans` 一律跳过 busy 条目，所以 `maint_segs` 在
     * 本函数解完锁后仍然有效，可以直接引用、不必拷贝。
     * v115b 复核：这条路是 v115 唯一另一处“锁外读 `extents`”的地方，它靠的就是
     * `busy`（而不是 `maint_pins`）—— 两个标记各自覆盖自己的临界区，互不重叠：
     *   busy       —— Map/Unmap 自己的两段式占位（本函数在锁内置位）；
     *   maint_pins —— AcquireImportedWritesFor 的锁外段（那个函数不置 busy）。
     * 两者同时存在时先看 busy，语义等价（都是“别动这条目”）。 */
    const Extent *maint_segs = nullptr;
    UINT32 maint_seg_count = 0;
    UINT64 maint_pa = 0;
    BYTES  maint_bytes = 0;
    BOOL   maint = false;
    LockAcquire();
    Entry *ep = SlotLocked(handle);
    if (ep) {
        if (!OwnedByLocked(*ep, owner)) { mismatch = true; holder = ep->owner_client; }
        else if (ep->busy) { mismatch = true; }          /* 并发 map 中，别拆它的台 */
        /* v115b：maint_pins > 0 表示 AcquireImportedWritesFor 正在锁外引用这条目的
         * `extents`/已钉物理页。拆表本身不释放页，但它会清 `needs_cache_maint` 并让
         * 槽位进入 busy 收尾，与锁外那段的意图互斥；而“谁持有段表指针”这份契约只能
         * 靠 maint_pins 表达（busy 只描述 Map/Unmap 自己）。宁可让客户端重试一次
         * Unmap，也不允许任何人在这段时间里改写条目状态。 */
        else if (ep->maint_pins > 0) { pinned = true; }
        else if (!ep->iova) { /* 没映射过：下面统一返回 Argument */ }
        else {
            if (ep->needs_cache_maint) {
                maint = true;
                maint_segs = ep->extents;
                maint_seg_count = ep->extent_count;
                maint_pa = ep->pa;
                maint_bytes = ep->bytes;
                ep->needs_cache_maint = false;
            }
            CareRemoveLocked((UINT32)(ep - entries_));   /* 不再映射 ⇒ 退出 care 索引 */
            iova = ep->iova;
            bytes = ep->bytes;
            vm_id = ep->vm_id;   /* GAP-22 Phase 2：按原地址空间拆表 */
            ep->iova = 0;
            ep->busy         = true;        /* 区间仍占用，直到锁外的 smmu_->Unmap 返回 */
            ep->pending_iova = iova;
        }
    }
    LockRelease();
    if (mismatch) {
        LOG_ERROR(TAG_GPU, GPU_BO,
                    "unmap refused (F2/busy): handle=0x%llx owner=%p caller=%p\n",
                    (unsigned long long)handle, holder, owner);
        TRACE_SPAN_END(tUnmap, TAG_GPU, GPU_BO, 0x14u, 0u);
        return Result::Argument;
    }
    if (pinned) {
        LOG_ERROR(TAG_GPU, GPU_BO,
                    "unmap refused (cache maint in flight): handle=0x%llx owner=%p\n",
                    (unsigned long long)handle, owner);
        TRACE_SPAN_END(tUnmap, TAG_GPU, GPU_BO, 0x14u, 0u);
        return Result::Busy;
    }
    if (!iova) {
        TRACE_SPAN_END(tUnmap, TAG_GPU, GPU_BO, 0x14u, 0u);
        return Result::Argument;
    }
    /* 锁外：先把 CPU 脏行刷到 DRAM（dc civac + dsb sy），再拆 PTE。 */
    if (maint) MaintainSpans(maint_segs, maint_seg_count, maint_pa, maint_bytes);
    /* GAP-22 Phase 2：UnmapVm 而不是 Unmap —— 进程 BO 只发 TLBIASID，绝不对
     * 单进程的映射变更发 TLBIALL（那会把另外 63 个进程的走表结果一起作废）。 */
    smmu_->UnmapVm(vm_id, iova, bytes);
    /* 收尾：PTE 已拆完，区间真正释放。busy 期间 Free 会直接返回 Busy（ReleaseAllFor
     * 也会跳过它），所以槽位不可能被回收/复用，按句柄重查是安全的。 */
    LockAcquire();
    if (Entry *done = SlotLocked(handle)) {
        done->busy         = false;
        done->pending_iova = 0;
    }
    LockRelease();
    LOG_VERBOSE(TAG_GPU, GPU_BO, "unmap handle=0x%llx vm=%u iova=0x%llx\n",
                (unsigned long long)handle, vm_id, (unsigned long long)iova);
    TRACE_SPAN_END(tUnmap, TAG_GPU, GPU_BO, 0x14u, (UINT64)bytes);
    return Result::Ok;
}

UINT32 A650BoArena::VmOf(UINT64 handle, const VOID *owner)
{
    if (!handle) return kKernelVm;
    UINT32 vm = kKernelVm;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) vm = ep->vm_id;
    }
    LockRelease();
    return vm;
}

Result A650BoArena::PaOf(UINT64 handle, UINT64 *pa, const VOID *owner)
{
    if (!handle || !pa) return Result::Argument;
    Result r = Result::Argument;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) {
            /* 多段 BO 取第一段：只给"整块连续"的内核缓冲（AllocMapped）用，
             * 那些条目 extents == nullptr、pa 就是整块基址。 */
            *pa = (ep->extents && ep->extent_count) ? ep->extents[0].pa : ep->pa;
            r = Result::Ok;
        }
    }
    LockRelease();
    return r;
}

Result A650BoArena::MaintainCache(UINT64 handle, const VOID *owner)
{
    if (!handle) return Result::Argument;
    Result r = Result::Argument;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) {
            MaintainEntryCache(*ep);
            r = Result::Ok;
        }
    }
    LockRelease();
    return r;
}

VOID A650BoArena::AcquireImportedWritesFor(const VOID *owner)
{
#ifdef DAGU_GPU_KERNEL
    if (!owner) return;
    /* v115b：**锁外直刷已缓存的段表**，零 `getPhysicalSegment`、零 `IOMalloc`、
     * 零 `md->retain/release`。
     *
     * v115 的做法是“锁内 retain descriptor + 拷 8 段快照，段数更多时锁外按 descriptor
     * 逐段 getPhysicalSegment”。真机 t=197.19s 触发：
     *   `panic: IOGMD: not wired for the IODMACommand @IOMemoryDescriptor.cpp:3252`
     *   栈：`AcquireImportedWritesFor+0x2f0 → MaintainByDescriptor →
     *        md->getPhysicalSegment → dmaCommandOperation`
     * 根因：`retain()` 只保 descriptor 这个 C++ 对象不析构，**不保 `prepare()` 的钉页
     * 计数** —— 锁外那段时间里并发 `BoFree`/`ReleaseAllFor` 照样能 `complete()` 解钉，
     * 于是 16 MiB / 4000 段的 IOSurface（> 8 段 ⇒ 必然走 descriptor 分支）一取
     * physical segment 就 panic；而且重走 4000 次 `getPhysicalSegment` 比直接读
     * 已经缓存在 `e.extents` 里的段表慢得多，本来就没有存在的理由。
     *
     * 现在的契约（`Entry::maint_pins`）：
     *   锁内 —— 只做“选中目标 + `maint_pins++`”，把 `extents` 指针 / pa / bytes 拷进
     *           一个 40 B 的 `Target`（8 个 = 320 B 栈，连段表副本都不拷）；
     *   锁外 —— 对这份**仍然有效**的段表刷 dc civac + dsb sy；
     *   复锁 —— 逐条 `maint_pins--`。
     * 因为 `maint_pins > 0` 时 `Free`/`Unmap`/`ReapOrphans` 一律拒绝（不摘槽、
     * 不 `FreeExtents`、不 `complete()`），`extents` 指向的段表与它描述的已钉物理页
     * 在这段时间里绝对存活 —— 不需要 retain，也根本不必碰 descriptor。
     *
     * 分批：一次锁内最多收集 kBatch 个目标（跳过 skip 个已处理的）；典型 1–4 个条目
     * （backboardd 的 1–2 个 scanout IOSurface），只有超过 8 个才需要第二轮。 */
    constexpr UINT32 kBatch = 8;   /* 一次锁内最多收集 8 个目标 */
    struct Target {
        UINT32 slot;              /* entries_ 下标：复锁后按它 --maint_pins */
        UINT64 pa;                /* 单段目标（extents == nullptr）的物理基址 */
        BYTES  bytes;
        const Extent *extents;    /* 段表本体：maint_pins > 0 期间绝对有效 */
        UINT32 extent_count;
    };
    Target batch[kBatch];
    UINT32 flushed = 0;
    UINT32 skip = 0;
    TRACE_SPAN_BEGIN(tCare);
    for (;;) {
        UINT32 n = 0;
        UINT32 skipped = 0;
        LockAcquire();
        for (UINT32 i = 0; i < care_count_ && n < kBatch; ++i) {
            const UINT32 slot = care_slots_[i];
            Entry &e = entries_[slot];
            if (!e.handle || e.owner_client != owner || !e.iova || e.busy ||
                !e.needs_cache_maint) {
                continue;
            }
            if (skipped < skip) { ++skipped; continue; }   /* 上一批已经刷过 */
            ++e.maint_pins;          /* 租借：锁外期间 Free/Unmap 一律 Busy */
            batch[n].slot         = slot;
            batch[n].pa           = e.pa;
            batch[n].bytes        = e.bytes;
            batch[n].extents      = e.extents;
            batch[n].extent_count = e.extent_count;
            ++n;
        }
        LockRelease();
        if (!n) break;
        /* ---- 锁外：刷 cache（可被抢占、可睡眠），不再挡任何其它客户端 ----
         * 这里只读 `t.extents`/`t.pa`；它们在 maint_pins > 0 期间一定存活。 */
        for (UINT32 i = 0; i < n; ++i) {
            const Target &t = batch[i];
            MaintainSpans(t.extents, t.extent_count, t.pa, t.bytes);
        }
        /* ---- 复锁：归还租借。槽位一定还是这条：pinned 期间没有任何路径能清槽 ---- */
        LockAcquire();
        for (UINT32 i = 0; i < n; ++i) {
            Entry &e = entries_[batch[i].slot];
            if (e.maint_pins) --e.maint_pins;
        }
        LockRelease();
        flushed += n;
        if (n < kBatch) break;
        skip += n;
    }
    /* 只在**真的刷了东西**时打点：绝大多数 Submit 的 care_count_ 为空（没有脏的导入
     * BO），无条件打点会和 WaitFence 的 0-timeout 轮询一样把通道冲爆。 */
    if (flushed) {
        __atomic_add_fetch(&cache_flushes_, flushed, __ATOMIC_RELAXED);
        TRACE_SPAN_END(tCare, TAG_GPU, GPU_BO, 0x11u, (UINT64)flushed);
    }
#else
    (void)owner;
#endif
}

/* =====================================================================================
 * v116 Phase 2：manifest 作用域的定向 cache 维护
 *   PublishImportedScoped —— Submit 之前：CPU 写过的字节刷到 DRAM 给 GPU 读；
 *   AcquireImportedScoped —— GPU 写退休之后：让 CPU 看见 GPU 写进 DRAM 的字节。
 * =====================================================================================
 * 与旧 `AcquireImportedWritesFor` 的关系是**子集优化**，不是替代。三条不变式原样继承：
 *   ① 锁外刷 cache 只允许读 `e.extents`（maint_pins > 0 期间它绝对存活）；
 *   ② 绝不在锁外 `getPhysicalSegment()`，绝不 retain descriptor（v115 panic 的直接原因）；
 *   ③ 选目标与 `maint_pins++` 必须在**同一把锁**里做完（否则锁外那段的段表可能已被 Free 摘除）。
 *
 * 决策本身（命中合并 / Seed-Skip / 代际）是纯元数据，**两种构建都编译**：host 单测
 * 要直接钉住"哪些 BO 该跳过、哪些该刷、gen 何时 +1"，否则这些契约只能靠真机日志反推。
 * 真正碰物理页的只有 MaintainSpansRange()（host 是空操作）。 */
namespace {

/* 一条访问命中：把 accesses[] 里同一 handle 的多条记录合并成**一段**区间。 */
struct AccessMatch {
    BOOL   matched;
    UINT64 min_lo;    /* 字节偏移（含） */
    UINT64 max_hi;    /* 字节偏移（不含） */
    UINT8  acc;       /* bit0=READ bit1=WRITE（所有命中条目的并集） */
    UINT64 cpu_tag;   /* 多条 tag 不同 ⇒ 0（"不知道谁改的" ⇒ 必须照常刷） */
    UINT32 lo_page;   /* min_lo >> 12 */
    UINT32 hi_page;   /* ceil(max_hi / 4096)：不含的上界页号，与 cleaned_hi_page 同口径 */
};

/* `mask`：PublishImportedScoped 传 3（读写都要看），AcquireImportedScoped 传 2（只看 GPU 写）。
 * 语义逐字对齐官方 NativeAdrenoVm.cpp:694-712 的合并循环：hi 一律裁到 BO 末尾
 * （客户端可能报超过 BO 的页数），lo >= hi 的条目不参与合并。 */
AccessMatch MatchAccesses(UINT64 handle, UINT64 bo_bytes, const ScopedAccess *accesses,
                          UINT32 count, UINT8 mask)
{
    AccessMatch m{};
    m.matched = false;
    m.min_lo  = bo_bytes;
    m.max_hi  = 0;
    m.acc     = 0;
    m.cpu_tag = 0;
    m.lo_page = 0;
    m.hi_page = 0;
    for (UINT32 i = 0; i < count; ++i) {
        const ScopedAccess &a = accesses[i];
        if (a.handle != handle) continue;
        const UINT8 eacc = (UINT8)(a.access & 3u);
        if (!eacc || !(eacc & mask)) continue;
        const UINT64 lo = (UINT64)a.offset_pages << 12;
        UINT64 hi = ((UINT64)a.offset_pages + (UINT64)a.page_count) << 12;
        if (hi > bo_bytes) hi = bo_bytes;
        if (lo >= hi || lo >= bo_bytes) continue;
        if (!m.matched) {
            m.min_lo  = lo;
            m.max_hi  = hi;
            m.cpu_tag = a.cpu_tag;
        } else {
            if (lo < m.min_lo) m.min_lo = lo;
            if (hi > m.max_hi) m.max_hi = hi;
            if (m.cpu_tag != a.cpu_tag) m.cpu_tag = 0;
        }
        m.acc |= eacc;
        m.matched = true;
    }
    if (m.matched) {
        m.lo_page = (UINT32)(m.min_lo >> 12);
        m.hi_page = (UINT32)((m.max_hi + 4095u) >> 12);
    }
    return m;
}

/* 分批刷 cache 的栈内目标。字段只带"锁外刷 cache 必需 + 复锁后回写 seed 必需"的那些：
 * BO 句柄/归属不用带 —— maint_pins > 0 期间没有任何路径能换掉槽位（Free/Unmap/
 * ReapOrphans 全部返回 Busy）。BO 上限 256 MiB ⇒ 字节偏移用 32 位就够（省 8 B/项）。 */
struct MaintTarget {
    UINT64 pa;            /* 单段目标（extents == nullptr）的物理基址 */
    UINT64 bytes;         /* 该 BO 的总字节数 */
    const A650BoArena::Extent *extents;   /* 文件作用域里必须写全类名（Extent 是嵌套类型） */
    UINT64 cpu_tag;       /* 本次命中区间的 tag（0 = 未跟踪） */
    UINT32 slot;          /* entries_ 下标：复锁后按它 --maint_pins / 回写 seed */
    UINT32 extent_count;
    UINT32 byte_off;      /* 命中区间起点（BO 内字节偏移） */
    UINT32 byte_len;      /* 命中区间长度 */
    UINT32 lo_page;       /* seed 覆盖判定的起始页（含） */
    UINT32 hi_page;       /* seed 覆盖判定的上界页（不含） */
};

} // namespace

/* 下面两个入口在 host 构建里跑**完整决策**，只有最后的 dc civac 是空操作（没有
 * phystokv、没有真实段表）。A650UserClient / 退休队列在两种构建里引用同一个符号名，
 * host 单测（tests/gpu_host_tests.cpp）直接驱动它们。 */
VOID A650BoArena::PublishImportedScoped(const VOID *owner, const ScopedAccess *accesses,
                                        UINT32 count, BOOL complete, BOOL has_cpu_tags)
{
    if (!owner) return;
    /* 回退策略：没发 manifest / 自报不完整 / 空清单 ⇒ 完全等于 v115b 的全量路径。
     * 这是"功能正确性不受新优化影响"的唯一兜底，任何异常都必须走这里。 */
    if (!complete || !accesses || !count) {
        AcquireImportedWritesFor(owner);
        return;
    }
    const BOOL seed_on = SeedSkipEnabled();
    /* kBatch = 8：一次锁内最多租借 8 个目标。8 × 64 B = 512 B，是这条路径的**全部**
     * 栈开销（XNU arm64 内核栈只有 16 KiB；Submit 那一层还有 vas/lens 1.5 KiB）。 */
    constexpr UINT32 kBatch = 8;
    MaintTarget batch[kBatch];
    static_assert(sizeof(MaintTarget) <= 64u, "v116: MaintTarget must stay 64 B");
    static_assert(sizeof(batch) <= 512u, "v116: scoped publish stack budget");
    UINT64 flushed = 0;
    UINT64 skipped = 0;
    UINT32 base = 0;
    TRACE_SPAN_BEGIN(tScopedPub);
    for (;;) {
        UINT32 n = 0;
        UINT32 total = 0;
        UINT32 end = 0;
        LockAcquire();
        total = care_count_;
        if (base >= total) { LockRelease(); break; }
        end = (total - base > kBatch) ? (base + kBatch) : total;
        for (UINT32 i = base; i < end; ++i) {
            const UINT32 slot = care_slots_[i];
            Entry &e = entries_[slot];
            /* 与 AcquireImportedWritesFor 完全相同的入选判据：只有"已映射进 GPU 且需要
             * CPU D-cache 维护"的条目才在 care 索引里，其余状态位只是并发兜底。 */
            if (!e.handle || e.owner_client != owner || !e.iova || e.busy ||
                !e.needs_cache_maint) {
                continue;
            }
            const AccessMatch m = MatchAccesses(e.handle, (UINT64)e.bytes, accesses, count, 3u);
            if (!m.matched || m.max_hi <= m.min_lo) {
                /* 这次提交根本没碰它（壁纸/图标/纯 READ 纹理）：一个字节都不刷。 */
                ++skipped;
                continue;
            }
            const BOOL gpu_writes = (m.acc & 2u) != 0;
            /* Seed-Skip：同 tag + 这次要刷的页区间已被上次刷过的区间完全覆盖 +
             * GPU 这次**不写** ⇒ 这批字节自上次刷完至今没人改过，再刷一遍纯浪费。
             * GPU 要写的条目绝不跳：CPU 脏行必须在 GPU 读/写之前落到 DRAM。 */
            const BOOL covered = has_cpu_tags && m.cpu_tag != 0 &&
                                 m.cpu_tag == e.last_cleaned_cpu_tag &&
                                 m.lo_page >= e.cleaned_lo_page &&
                                 m.hi_page <= e.cleaned_hi_page;
            if (seed_on && covered && !gpu_writes) {
                ++skipped;
                continue;
            }
            ++e.maint_pins;          /* 租借：锁外期间 Free/Unmap 一律 Busy */
            batch[n].pa           = e.pa;
            batch[n].bytes        = (UINT64)e.bytes;
            batch[n].extents      = e.extents;
            batch[n].cpu_tag      = m.cpu_tag;
            batch[n].slot         = slot;
            batch[n].extent_count = e.extent_count;
            batch[n].byte_off     = (UINT32)m.min_lo;
            batch[n].byte_len     = (UINT32)(m.max_hi - m.min_lo);
            batch[n].lo_page      = m.lo_page;
            batch[n].hi_page      = m.hi_page;
            ++n;
        }
        LockRelease();
        if (n) {
            /* ---- 锁外：逐段裁子区间刷（可被抢占、可睡眠），不再挡任何其它客户端 ---- */
            for (UINT32 i = 0; i < n; ++i) {
                const MaintTarget &t = batch[i];
                MaintainSpansRange(t.extents, t.extent_count, t.pa, t.bytes,
                                   (UINT64)t.byte_off, (UINT64)t.byte_len);
            }
            /* ---- 复锁：回写 seed 覆盖区间 + 归还租借。槽位一定还是这条 ---- */
            LockAcquire();
            for (UINT32 i = 0; i < n; ++i) {
                Entry &e = entries_[batch[i].slot];
                if (!has_cpu_tags || batch[i].cpu_tag == 0) {
                    /* 客户端不跟踪（或这次没带 tag）⇒ 清掉"已刷过"的历史：
                     * 下一次必须老老实实刷，绝不能拿一个来路不明的 tag 命中。 */
                    e.last_cleaned_cpu_tag = 0;
                    e.cleaned_lo_page = 0;
                    e.cleaned_hi_page = 0;
                } else if (batch[i].cpu_tag != e.last_cleaned_cpu_tag) {
                    e.last_cleaned_cpu_tag = batch[i].cpu_tag;
                    e.cleaned_lo_page = batch[i].lo_page;
                    e.cleaned_hi_page = batch[i].hi_page;
                } else if (batch[i].lo_page <= e.cleaned_hi_page &&
                           batch[i].hi_page >= e.cleaned_lo_page) {
                    /* 同 tag 且区间相交：合并（连续两次刷相邻子区间后覆盖整块）。 */
                    if (batch[i].lo_page < e.cleaned_lo_page) e.cleaned_lo_page = batch[i].lo_page;
                    if (batch[i].hi_page > e.cleaned_hi_page) e.cleaned_hi_page = batch[i].hi_page;
                } else {
                    /* 同 tag 但区间不相交：整体替换。**绝不**把中间没刷过的空洞
                     * claim 成"已刷过"——那会让下一次真的脏的区间被误跳过。 */
                    e.cleaned_lo_page = batch[i].lo_page;
                    e.cleaned_hi_page = batch[i].hi_page;
                }
                if (e.maint_pins) --e.maint_pins;
            }
            LockRelease();
            flushed += n;
        }
        if (end >= total) break;
        base = end;
    }
    if (flushed) __atomic_add_fetch(&cache_flushes_, flushed, __ATOMIC_RELAXED);
    if (skipped) __atomic_add_fetch(&cache_skips_, skipped, __ATOMIC_RELAXED);
    /* 只在真的刷了东西时打点（理由同 AcquireImportedWritesFor）。 */
    if (flushed) TRACE_SPAN_END(tScopedPub, TAG_GPU, GPU_BO, 0x11u, flushed);
}

VOID A650BoArena::AcquireImportedScoped(const VOID *owner, const ScopedAccess *accesses,
                                        UINT32 count, BOOL complete)
{
    if (!owner) return;
    if (!complete || !accesses || !count) {
        AcquireImportedWritesFor(owner);
        return;
    }
    constexpr UINT32 kBatch = 8;
    MaintTarget batch[kBatch];
    static_assert(sizeof(batch) <= 512u, "v116: scoped acquire stack budget");
    UINT64 flushed = 0;
    UINT64 skipped = 0;
    UINT32 base = 0;
    TRACE_SPAN_BEGIN(tScopedAcq);
    for (;;) {
        UINT32 n = 0;
        UINT32 total = 0;
        UINT32 end = 0;
        LockAcquire();
        total = care_count_;
        if (base >= total) { LockRelease(); break; }
        end = (total - base > kBatch) ? (base + kBatch) : total;
        for (UINT32 i = base; i < end; ++i) {
            const UINT32 slot = care_slots_[i];
            Entry &e = entries_[slot];
            if (!e.handle || e.owner_client != owner || !e.iova || e.busy ||
                !e.needs_cache_maint) {
                continue;
            }
            /* 只看 GPU **写**：纯 READ 的纹理/壁纸/图标 100% 跳过 —— 这正是
             * 退休路径上省下来的另一半（旧实现每次 WaitFence 全量刷一遍）。 */
            const AccessMatch m = MatchAccesses(e.handle, (UINT64)e.bytes, accesses, count, 2u);
            if (!m.matched || m.max_hi <= m.min_lo) {
                ++skipped;
                continue;
            }
            ++e.maint_pins;
            batch[n].pa           = e.pa;
            batch[n].bytes        = (UINT64)e.bytes;
            batch[n].extents      = e.extents;
            batch[n].cpu_tag      = 0;
            batch[n].slot         = slot;
            batch[n].extent_count = e.extent_count;
            batch[n].byte_off     = (UINT32)m.min_lo;
            batch[n].byte_len     = (UINT32)(m.max_hi - m.min_lo);
            batch[n].lo_page      = m.lo_page;
            batch[n].hi_page      = m.hi_page;
            ++n;
        }
        LockRelease();
        if (n) {
            for (UINT32 i = 0; i < n; ++i) {
                const MaintTarget &t = batch[i];
                MaintainSpansRange(t.extents, t.extent_count, t.pa, t.bytes,
                                   (UINT64)t.byte_off, (UINT64)t.byte_len);
            }
            LockAcquire();
            for (UINT32 i = 0; i < n; ++i) {
                Entry &e = entries_[batch[i].slot];
                if (e.maint_pins) --e.maint_pins;
                /* 代际在**刷完之后**才递增：客户端轮询到 gen 变化时，这批字节
                 * 一定已经对 CPU 可见（否则就是"看到新代却读到旧像素"）。 */
                ++e.surface_gen;
                /* GPU 覆写过这批字节 ⇒ seed 知识作废：下一次 CPU 改同样的 tag
                 * 也绝不能因为 tag 相同就被跳过（那会把 GPU 新写的像素留在 DRAM
                 * 里读不到，或反过来把 CPU 脏行盖上去）。 */
                e.last_cleaned_cpu_tag = 0;
                e.cleaned_lo_page = 0;
                e.cleaned_hi_page = 0;
            }
            LockRelease();
            flushed += n;
        }
        if (end >= total) break;
        base = end;
    }
    if (flushed) __atomic_add_fetch(&cache_flushes_, flushed, __ATOMIC_RELAXED);
    if (skipped) __atomic_add_fetch(&cache_skips_, skipped, __ATOMIC_RELAXED);
    if (flushed) TRACE_SPAN_END(tScopedAcq, TAG_GPU, GPU_BO, 0x12u, flushed);
}

Result A650BoArena::SurfaceGen(const VOID *owner, UINT64 handle, UINT64 *gen_out)
{
    if (!gen_out) return Result::Argument;
    *gen_out = 0;
    if (!handle) return Result::Ok;
    UINT64 gen = 0;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) gen = ep->surface_gen;
    }
    LockRelease();
    *gen_out = gen;
    return Result::Ok;
}

VOID A650BoArena::CacheMaintStats(UINT64 *flushes, UINT64 *skips)
{
    if (flushes) *flushes = __atomic_load_n(&cache_flushes_, __ATOMIC_RELAXED);
    if (skips) *skips = __atomic_load_n(&cache_skips_, __ATOMIC_RELAXED);
}

BOOL A650BoArena::SeedSkipEnabled()
{
#ifdef DAGU_GPU_KERNEL
    if (!seed_skip_known_) {
        /* `dagu-gpu-manifest-seed`（默认 1）。缺省开启：这是 v116 省 CPU 的关键一击，
         * 关掉它只用于"怀疑 Seed-Skip 误跳过导致画面陈旧"时的二分回退。 */
        INT32 want = 1;
        if (PE_parse_boot_argn("dagu-gpu-manifest-seed", &want, sizeof(want))) {
            seed_skip_ = (want != 0);
        } else {
            seed_skip_ = true;
        }
        seed_skip_known_ = true;
    }
#else
    /* host 构建没有 boot-arg 可读：保持默认（开）。显式碰一下门闩，否则
     * -Wunused-private-field（host 单测构建开了 -Werror）会因为它只在该被编译掉的
     * 分支里被赋值而报错。 */
    seed_skip_known_ = true;
#endif
    return seed_skip_;
}

/* 归属按**连接实例**（`AGXDeviceUserClient *this`），不按 pid。
 * 理由见头文件：fl36 里同一个 backboardd 先建长连接 `open#5`（持有全部 BO），
 * 再开关 `open#6`(0x41476814)/`#7`(0x41476802)/`#8`(0x41476803) 这些 0-call 短连接；
 * 按 pid 回收时短连接的 clientClose 会把长连接的 BO 一起释放 ⇒ 长连接随后
 * `BoCpuMap`/`BoMap` 拿 `BadArgument`（`unknown handle`）⇒ `SIGABRT xstat=0x6`。
 * `pid` 只用于日志，不参与任何判定。 */
VOID A650BoArena::SetOwner(UINT64 handle, const void *client, int pid)
{
    if (!handle) return;
    /* P0：原来这里**无锁**遍历 entries_ 并写 owner_client/owner_pid，与并发的
     * Alloc/Map/Free/Lookup 是数据竞争（真机后果是"归属指针被读到一半/被另一个线程
     * 的整槽清零覆盖"，表现为别人连接突然拿到这笔 BO 或自己被拒）。归属字段和其它
     * 元数据在同一把锁下，所以这里必须进临界区；查找复用 O(1) 的 SlotLocked。 */
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        ep->owner_client = client;   /* nullptr = 内核内部缓冲（无归属） */
        ep->owner_pid    = pid;      /* 仅日志诊断 */
    }
    LockRelease();
}

/* F3：一次只摘一笔、解完锁再释放。
 * 旧实现是“持 entries_ 直接调 Free()”，而 Free 内部会 smmu_->Unmap（MMIO + 锁）
 * 与释放描述符（可能阻塞）；而且它在遍历时改正在遍历的表。这里改成
 * “锁内找下一个属于该 owner 的句柄 → 解锱 → Free → 再来一轮”。 */
UINT32 A650BoArena::ReleaseAllFor(const void *client, int pid)
{
    /* 保护内核内部缓冲：`owner_client == nullptr` 的条目不属于任何用户连接，
     * 任何 `ReleaseAllFor(nullptr, …)` 都必须是无操作（不能用 pid 兜底）。 */
    if (!client) return 0;

    /* ---- v110：进循环前先把该 owner 名下所有条目的**映射租约清零** ----
     * 前提（调用方契约）：clientClose / clientDied / free 已先调用 `dropViews()`，
     * 用 `removeMappingForDescriptor()` 把 IOMemoryMap 全拆了。租约在这里只为
     * "BoFree 时还有映射" 服务；连接已经在收尾，之后不会再有 BoCpuMap。
     * 不清零的话 Free 一律回 Busy，BO 只能永久孤立（fl27 的 never_unmap 形态）。 */
    LockAcquire();
    for (UINT32 i = 0; i < kMaxBo; i++) {
        Entry &e = entries_[i];
        if (e.handle && e.owner_client == client && e.leases) e.leases = 0;
    }
    LockRelease();

    UINT32 released = 0, deferred = 0;
    for (;;) {
        UINT64 handle = 0;
        LockAcquire();
        for (UINT32 i = 0; i < kMaxBo; i++) {
            Entry &e = entries_[i];
            if (!e.handle || e.owner_client != client) continue;
            /* busy = 正在被另一个线程 map，这一轮先跳过，下一轮再看。 */
            if (e.busy) continue;
            handle = e.handle;
            break;
        }
        LockRelease();
        if (!handle) break;   /* 这个连接名下已经没有可回收的 BO */

        const Result r = Free(handle, client);   /* Free 内部会 Unmap + 释放描述符/段表 */
        if (r == Result::Busy) {
            /* 仍然拒绝（busy / **maint_pins**（cache 维护租借）/ unreleasable /
             * 仍有租约）：只摘归属、做孤立标记，内存留到下一次 Alloc 的 ReapOrphans
             * 在安全时回收。v115b：这里**绝不**强清 maint_pins > 0 的条目 —— 只清
             * 归属指针，段表/descriptor 一律不碰（否则又会把锁外那段正在引用的
             * extents 抽走）。ReapOrphans 也跳过 maint_pins > 0，所以它只会在租借
             * 归还后才真正走 Free 释放。 */
            LockAcquire();
            Entry *ep = SlotLocked(handle);
            if (ep && ep->owner_client == client) {
                ep->owner_client = nullptr;
                ep->owner_pid = 0;
                ep->orphaned = true;
            }
            LockRelease();
            ++deferred;
        } else if (r == Result::Ok) {
            ++released;
        } else {
            /* 句柄已经不在了 / 被并发改掉：重来一轮，不无限循环。 */
            break;
        }
    }
    UINT32 live_now = 0;
    LockAcquire();
    live_now = live_;
    LockRelease();
    if (released || deferred) {
        LOG_DEBUG(TAG_GPU, GPU_BO,
                   "clientClose client=%p pid=%d released %u BO(s), deferred %u, arena live=%u\n",
                   (const void *)client, pid, released, deferred, live_now);
    }
    if (deferred) {
        LOG_WARN(TAG_GPU, GPU_BO,
                 "client %p pid=%d left %u BO(s) unreleased (orphaned); reaped on a later alloc\n",
                 (const void *)client, pid, deferred);
    }
    return released;
}

/* 回收孤立 BO：只有租约归零（用户映射已拆）时才安全释放。
 * 调用点：Alloc 入口（分配压力下自然回收）。同样“锁内取句柄、锁外 Free”。 */
UINT32 A650BoArena::ReapOrphans()
{
    UINT32 reaped = 0;
    for (;;) {
        UINT64 handle = 0;
        LockAcquire();
        for (UINT32 i = 0; i < kMaxBo; i++) {
            Entry &e = entries_[i];
            /* busy / maint_pins 都表示"这条目的段表与页正在被锁外引用"：跳过它
             * 继续找别的孤立 BO，否则 Free 返回 Busy 会把整个回收循环提前 break。 */
            if (!e.handle || !e.orphaned || e.busy || e.maint_pins > 0) continue;
            handle = e.handle;
            break;
        }
        LockRelease();
        if (!handle) break;
        if (Free(handle) == Result::Ok) { ++reaped; continue; }
        /* 还是 Busy（租约/在途映射没消失）：**保留 orphaned 标记**，等下一次 Alloc
         * 再来；只跳出循环，否则这里会一直转（Free 不会改变 orphaned）。 */
        break;
    }
    if (reaped) {
        UINT32 live_now = 0;
        LockAcquire();
        live_now = live_;
        LockRelease();
        LOG_DEBUG(TAG_GPU, GPU_BO, "reaped %u orphaned BO(s), arena live=%u\n", reaped, live_now);
    }
    return reaped;
}

/* ---- v110：两段式 Free ----
 * 锁内：校验归属 / busy / unreleasable / **映射租约**，通过后把整个 Entry 摘到局部
 *       副本并把槽位清空（同时推进 generation）—— 保证任何并发路径立刻看不到它，
 *       也保证不会双释放。
 * 锁外：smmu_->Unmap → descriptor->complete() → release() → 释放段表 → LOG_*。
 *
 * v110 起这里**没有** `IOFreeContiguous`，也**没有** `getRetainCount() > 1` 释放门禁：
 * 用户映射的生命期由 `leases` 显式记录（BoCpuMap/BoCpuUnmap），关闭路径先
 * `dropViews()` 再 `ReleaseAllFor()`。旧门禁之所以会失控，是因为它读的是按需创建的
 * 描述符的引用计数 —— 而现在用户映射直接持有**本体** descriptor 的引用，释放只走
 * complete()+release()，页由 vm_object 管，pmap 不会指着已回收的页。 */
Result A650BoArena::Free(UINT64 handle, const VOID *owner)
{
    if (!handle) return Result::Argument;
    TRACE_SPAN_BEGIN(tFree);
    BOOL mismatch = false, busy = false, unreleasable = false, deferred = false;
    BOOL pinned = false;   /* v115b：cache 维护租借中，绝不拆表/complete() */
    const VOID *holder = nullptr;
    UINT64 unmapped_iova = 0;
    BYTES  unmapped_bytes = 0;
    UINT32 unmapped_vm = kKernelVm;
    Entry taken{};
    LockAcquire();
    Entry *ep = SlotLocked(handle);
    if (!ep) {
        LockRelease();
        TRACE_SPAN_END(tFree, TAG_GPU, GPU_BO, 0x15u, 0u);
        return Result::Argument;
    }
    if (!OwnedByLocked(*ep, owner)) { mismatch = true; holder = ep->owner_client; }
    else if (ep->busy) { busy = true; }
    /* v115b：care 维护正在锁外引用这条目的 extents/已钉页。摘槽 + FreeExtents +
     * complete() 会把它们抽走（v115 真机 panic：`IOGMD: not wired for the
     * IODMACommand`）。与 busy 一样只回 Busy，什么都不动。 */
    else if (ep->maint_pins > 0) { pinned = true; }
    else if (ep->unreleasable) { unreleasable = true; }
    else if (ep->leases > 0) {
        /* **fl27 防回归**：客户端走了 never_unmap 直接 BoFree —— 用户 PTE 还活着，物理
         * 页不能回收，但**必须立刻把 GPU 侧的 iova 交还**。客户端（Turnip）已经认为这段
         * VA 可重用，我们留着它会让下一个同地址 BoMap 被重叠检查拒成 BadArgument
         * （fl27：`map refused (overlaps BO handle=…: [0x70000000,+0x8000) vs requested
         * [0x70005000,+0x20000))`，之后客户端关连接复位）。
         * 拆开"解除映射"与"释放内存"两件事：iova 现在归还（锁内置 0，Unmap 在锁外），
         * 内存等租约归零（ReleaseAllFor 或下一次 ReapOrphans）。
         * 只有 `owner == nullptr`（内核回收路径）才打 orphaned；有归属时留给
         * ReleaseAllFor 按**连接实例**回收，避免别的连接关掉时把活着的 BO 收走（fl36）。 */
        unmapped_iova  = ep->iova;
        unmapped_bytes = ep->bytes;
        unmapped_vm    = ep->vm_id;
        ep->iova = 0;
        /* 与 Unmap() 同样的占位纪律：iova 已置 0，但 PTE 还在，直到锁外那次
         * smmu_->Unmap 返回。把被拆的区间挂到 busy/pending_iova 上，否则并发 Map
         * 会往正在被拆的页表里建新 PTE（留下一半的假映射）。 */
        if (unmapped_iova) {
            ep->busy        = true;
            ep->pending_iova = unmapped_iova;
        }
        /* 映射已交还（iova = 0）：下一步摸不到这批页，不必再刷 cache。 */
        ep->needs_cache_maint = false;
        CareRemoveLocked((UINT32)(ep - entries_));
        if (!owner) ep->orphaned = true;
        deferred = true;
    } else {
        /* 摘槽：之后任何并发路径都看不到这笔 BO，所以不可能双释放。 */
        taken = *ep;
        const UINT32 slot = (UINT32)(ep - entries_);
        CareRemoveLocked(slot);   /* 槽位即将清空：care 索引里不能留悬空项 */
        if (++generations_[slot] == 0) generations_[slot] = 1;   /* generation 0 保留给"空槽" */
        /* 整条清空：handle/iova/bytes 以外，`busy`/`pending_iova`/`leases` 也一并归零
         * （Entry{} 的默认成员初始化）—— 否则下一个抢占该槽的 BO 会带着“在途区间”。 */
        *ep = Entry{};
        if (live_) --live_;
    }
    const UINT32 live_now = live_;
    LockRelease();

    if (mismatch) {
        LOG_ERROR(TAG_GPU, GPU_BO,
                    "free refused (F2: handle=0x%llx belongs to another connection owner=%p caller=%p)\n",
                    (unsigned long long)handle, holder, owner);
        TRACE_SPAN_END(tFree, TAG_GPU, GPU_BO, 0x15u, 0u);
        return Result::Argument;
    }
    if (busy) {
        LOG_ERROR(TAG_GPU, GPU_BO, "free refused (concurrent map in flight): handle=0x%llx\n",
                    (unsigned long long)handle);
        TRACE_SPAN_END(tFree, TAG_GPU, GPU_BO, 0x15u, 0u);
        return Result::Busy;
    }
    if (pinned) {
        /* v116：**降级为 DEBUG + 限流**。v115 真机上一次退避成功之后，这条路径会在
         * 关连接/收尾时被反复触发（ReleaseAllFor 每轮 Free 都可能撞上正在刷 cache 的
         * 租借），每次一条 ERROR 就把 msgbuf 冲爆、还会把真正的故障淹掉。语义不变：
         * 仍然**不摘槽、不释放**，仍然返回 Busy 让调用方下一轮再试。 */
        static UINT32 sFreePinnedLogs = 0;
        const UINT32 n = __sync_add_and_fetch(&sFreePinnedLogs, 1u);
        if (n <= 3u || (n % 1024u) == 0u) {
            LOG_DEBUG(TAG_GPU, GPU_BO,
                        "free deferred (cache maint in flight): handle=0x%llx owner=%p (#%u)\n",
                        (unsigned long long)handle, owner, n);
        }
        TRACE_SPAN_END(tFree, TAG_GPU, GPU_BO, 0x15u, 0u);
        return Result::Busy;
    }
    if (unreleasable) {
        LOG_ERROR(TAG_GPU, GPU_BO, "free refused (unreleasable BO): handle=0x%llx owner=%p\n",
                    (unsigned long long)handle, owner);
        TRACE_SPAN_END(tFree, TAG_GPU, GPU_BO, 0x15u, 0u);
        return Result::Busy;
    }
    if (deferred) {
        if (unmapped_iova) {
            /* GAP-22 Phase 2：按这笔 BO 所在的地址空间拆表（进程 VM 只发 TLBIASID）。 */
            smmu_->UnmapVm(unmapped_vm, unmapped_iova, unmapped_bytes);
            /* 收尾：PTE 已拆完，区间真正释放（与 Unmap() 的收尾一致）。 */
            LockAcquire();
            if (Entry *done = SlotLocked(handle)) {
                if (done->busy && done->pending_iova == unmapped_iova) {
                    done->busy         = false;
                    done->pending_iova = 0;
                }
            }
            LockRelease();
            LOG_DEBUG(TAG_GPU, GPU_BO,
                        "free deferred (cpu mapping alive): released iova=0x%llx of handle=0x%llx, "
                        "memory kept (leases pending)\n",
                        (unsigned long long)unmapped_iova, (unsigned long long)handle);
        }
        TRACE_SPAN_END(tFree, TAG_GPU, GPU_BO, 0x15u, (UINT64)unmapped_bytes);
        return Result::Busy;
    }

    /* ---- 锁外：所有可能阻塞 / 重新进入本类的动作 ----
     * taken 是槽位的**局部副本**（槽位已在锁内清空），所以这里怎么释放都不会
     * 碰到共享元数据；FreeExtents 要回写 extent 字段，也只是写这份副本。 */
    if (taken.iova) {
        if (taken.needs_cache_maint) MaintainEntryCache(taken);
        /* 释放前先把映射摘掉；按 BO 自己所属的 VM 摘（否则会去拆另一张页表）。 */
        smmu_->UnmapVm(taken.vm_id, taken.iova, taken.bytes);
    }
#ifdef DAGU_GPU_KERNEL
    /* complete() 失败 ⇒ 说明还有 IOMemoryMap 握着它：**绝不 release**，隔离泄漏
     * （对齐上游 NativeAdrenoMemory.cpp:492-495）。 */
    (void)ReleaseEntryDescriptor(&taken);
    FreeExtents(&taken);   /* 只还段表：页随 descriptor 的 vm_object 一起回去 */
#endif
    LOG_VERBOSE(TAG_GPU, GPU_BO, "free handle=0x%llx vm=%u iova=0x%llx bytes=0x%llx live=%u\n",
               (unsigned long long)handle, taken.vm_id, (unsigned long long)taken.iova,
               (unsigned long long)taken.bytes, live_now);
    TRACE_SPAN_END(tFree, TAG_GPU, GPU_BO, 0x15u, (UINT64)taken.bytes);
    return Result::Ok;
}

/* ---- 只读访问器：锁内取字段，锁外不做事（它们本来就不阻塞）----
 * 每个都带 owner：F2 要求“别的连接既不能读写、也不能探到”这些 BO。
 * 归属不匹配统一返回 Argument（与“不存在”同一个返回码），并把双方指针打进日志，
 * 便于从真机日志看出是“客户端 bug”还是“被枚举”。 */
Result A650BoArena::Lookup(UINT64 handle, UINT64 *iova, BYTES *bytes, const VOID *owner)
{
    if (!handle) return Result::Argument;
    Result r = Result::Argument;
    UINT64 got_iova = 0;
    BYTES got_bytes = 0;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) {
            got_iova = ep->iova;
            got_bytes = ep->bytes;
            r = Result::Ok;
        }
    }
    LockRelease();
    if (r != Result::Ok) {
        if (owner) {
            LOG_ERROR(TAG_GPU, GPU_BO, "lookup refused (unknown handle or F2 owner mismatch): "
                        "handle=0x%llx caller=%p\n", (unsigned long long)handle, owner);
        }
        return r;
    }
    if (iova) *iova = got_iova;
    if (bytes) *bytes = got_bytes;
    return Result::Ok;
}

/* Submit 的批量校验（P0 → v115）：**一次加锁**校验全部 N 个 IB。
 * 旧路径每个 IB 要 3 次加锁（Lookup + VmOf + 失败日志里再 VmOf 一次），128 个 IB
 * 就是 384 次互斥锁进出 —— 都在 CP 提交热路径上，且与 Alloc/Free 抢同一把锁。
 *
 * v115：把"IB 必须落在自己的 BO 内 / 必须属于本连接的地址空间"这两条判据也挪进
 * 同一把锁。于是调用方不再需要把 BO 基址、BO 长度、vm_id 三个数组带回用户态栈上
 * （handles/bo_bytes/bo_vms = 2.5 KiB 内核栈），只要 vas/lens 两个输出数组。
 * 语义一点没松：仍然要么整批通过、要么整笔拒绝，归属判据仍是 OwnedByLocked。
 *
 * 长度校验的写法与旧 SubmitCore 逐字同构（先做减法再比较），避免
 * `iova + bytes` 溢出绕过上限：
 *   start < bo_iova                 → 块起点在 BO 之前
 *   start - bo_iova > bo_bytes      → 偏移超出 BO
 *   len > bo_bytes - (start - bo_iova) → 块尾超出 BO
 */
Result A650BoArena::LookupMany(const abi::SubmitBuffer *bufs, UINT32 count, const VOID *owner,
                               UINT32 want_vm, UINT64 *out_iovas, UINT32 *out_lens)
{
    if (!bufs || !count || !out_iovas || !out_lens) return Result::Argument;
    Result r = Result::Ok;
    const CHAR8 *why = nullptr;
    UINT64 bad = 0;
    const VOID *holder = nullptr;
    LockAcquire();
    for (UINT32 i = 0; i < count; ++i) {
        const UINT64 handle = bufs[i].handle;
        const UINT64 start = bufs[i].iova;
        const UINT64 len = bufs[i].bytes;
        Entry *ep = SlotLocked(handle);
        if (!ep || !OwnedByLocked(*ep, owner)) {
            r = Result::Argument;
            why = "unknown handle or owner mismatch";
            bad = handle;
            holder = ep ? ep->owner_client : nullptr;
            break;
        }
        /* 地址空间必须匹配（默认 kKernelVm 兼容没有独立 VM 的后端）。 */
        if (ep->vm_id != want_vm) {
            r = Result::Argument;
            why = "IB vm mismatch";
            bad = handle;
            holder = ep->owner_client;
            break;
        }
        /* 块长必须非 0 且 4 字节对齐（CP 以 dword 取指）。 */
        if (!len || (len & 3ull)) {
            r = Result::Argument;
            why = "IB length is zero or not dword aligned";
            bad = handle;
            holder = ep->owner_client;
            break;
        }
        /* 区间必须完整落在 BO 内：客户端发的是"BO 基址 + 块内偏移"。 */
        if (start < ep->iova || start - ep->iova > ep->bytes ||
            len > ep->bytes - (start - ep->iova)) {
            r = Result::Argument;
            why = "IB range is not inside its BO";
            bad = handle;
            holder = ep->owner_client;
            break;
        }
        out_iovas[i] = start;              /* CP 真正要取的 IOVA（基址 + 块内偏移） */
        out_lens[i] = (UINT32)len;
    }
    LockRelease();
    /* 日志一律在锁外打：LOG_ERROR 要拿控制台缓冲，不该出现在提交热路径的临界区里。 */
    if (r != Result::Ok && owner) {
        LOG_ERROR(TAG_GPU, GPU_BO,
                  "submit refused (batch): %s handle=0x%llx owner=%p caller=%p (index of %u)\n",
                  why ? why : "rejected", (unsigned long long)bad, holder, owner, count);
    }
    return r;
}

BOOL A650BoArena::IsImported(UINT64 handle, const VOID *owner)
{
    if (!handle) return false;
    BOOL imported = false;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) imported = ep->imported;
    }
    LockRelease();
    return imported;
}

BOOL A650BoArena::IsReadOnly(UINT64 handle, const VOID *owner)
{
    if (!handle) return false;
    BOOL ro = false;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) ro = ep->read_only;
    }
    LockRelease();
    return ro;
}

Result A650BoArena::CpuToken(UINT64 handle, UINT32 *token, const VOID *owner)
{
    if (!handle || !token) return Result::Argument;
    UINT32 got = 0;
    BOOL ok = false;
    BOOL is_imported = false;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) {
            if (ep->imported || !ep->token) is_imported = true;
            else { got = ep->token; ok = true; }
        }
    }
    LockRelease();
    if (is_imported) return Result::Unsupported;
    if (!ok) {
        if (owner) {
            LOG_ERROR(TAG_GPU, GPU_BO, "cpu token refused (F2/unmatched): handle=0x%llx caller=%p\n",
                        (unsigned long long)handle, owner);
        }
        return Result::Argument;
    }
    *token = got;
    return Result::Ok;
}

Result A650BoArena::Mapping(UINT64 handle, void **cpu, BYTES *bytes, const VOID *owner)
{
    if (!handle || !cpu) return Result::Argument;
#ifdef DAGU_GPU_KERNEL
    void *va = nullptr;
    BYTES got = 0;
    BOOL found = false;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) {
            found = true;
            got = ep->bytes;
            /* 只有 Contig 背衬有内核 VA，而它的 descriptor 是 IOBufferMemoryDescriptor；
             * System 背衬（kIOMemoryMapperNone）根本没有内核映射，导入 BO 的页属于
             * 调用方任务、也不该拿内核 VA —— 这两种一律返回 MemoryFailed。
             * getBytesNoCopy() 只读描述符里缓存的值，不阻塞；仍在锁内调用是为了避免
             * ep 被并发 Free 摘掉。 */
            if (ep->backing == Entry::Backing::Contig && ep->descriptor) {
                IOBufferMemoryDescriptor *bmd =
                    reinterpret_cast<IOBufferMemoryDescriptor *>(ep->descriptor);
                va = bmd->getBytesNoCopy();
            }
        }
    }
    LockRelease();
    if (!found) return Result::Argument;
    if (!va) return Result::MemoryFailed;
    *cpu = va;
    if (bytes) *bytes = got;
    return Result::Ok;
#else
    (void)owner;
    (void)bytes;
    LockAcquire();
    Entry *ep = SlotLocked(handle);
    const BOOL found = ep != nullptr;
    LockRelease();
    if (!found) return Result::Argument;
    *cpu = nullptr;
    return Result::Unsupported;
#endif
}

/* ---- v110：CPU 映射租约 ----
 * 与上游 NativeAdrenoUserClient.cpp:802-827 的 `mapping_leases` 一一对应：
 * BoCpuMap 取一份（`leases++`，token = slot + 1），BoCpuUnmap 还一份。
 * 这样"用户 PTE 是否还指着这块内存"由**我们自己**记账，不再靠
 * `md->getRetainCount() > 1` 去猜（旧门禁在 Corpse 场景下永远猜错）。 */
Result A650BoArena::Lease(UINT64 handle, UINT32 *outToken, const VOID *owner)
{
    if (!handle || !outToken) return Result::Argument;
    Result r = Result::Ok;
    UINT32 token = 0;
    const VOID *holder = nullptr;
    LockAcquire();
    Entry *ep = SlotLocked(handle);
    if (!ep) {
        r = Result::Argument;
    } else if (!OwnedByLocked(*ep, owner)) {
        holder = ep->owner_client;
        r = Result::Argument;
    } else if (ep->imported) {
        r = Result::Unsupported;      /* 导入 BO 的页归调用方任务，禁止再映一遍 */
    } else if (!ep->descriptor) {
        r = Result::Argument;         /* 没有 owning descriptor 就交不出映射 */
    } else if (ep->unreleasable) {
        r = Result::Argument;         /* 上游同样把 unreleasable 拒成 BadArgument */
    } else if (ep->leases == 0xFFFFFFFFu) {
        r = Result::MemoryFailed;     /* 上游返回 kIOReturnNoResources */
    } else {
        ++ep->leases;
        token = ep->token ? ep->token : ((UINT32)(ep - entries_) + 1);
    }
    LockRelease();
    if (r != Result::Ok) {
        if (holder) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                      "lease refused (F2: handle=0x%llx belongs to another connection owner=%p caller=%p)\n",
                      (unsigned long long)handle, holder, owner);
        }
        return r;
    }
    *outToken = token;
    return Result::Ok;
}

Result A650BoArena::Unlease(UINT64 handle, UINT32 token, const VOID *owner)
{
    if (!handle || !token) return Result::Argument;
    Result r = Result::Argument;
    const VOID *holder = nullptr;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (!OwnedByLocked(*ep, owner)) {
            holder = ep->owner_client;
        } else if (token != (ep->token ? ep->token : ((UINT32)(ep - entries_) + 1))) {
            /* token 不匹配：客户端拿错了钥匙 —— 绝不去减别人的计数。 */
            r = Result::Argument;
        } else if (ep->leases == 0) {
            r = Result::Busy;         /* 没有可归还的租约（重复 unmap / 已回收） */
        } else {
            --ep->leases;
            r = Result::Ok;
        }
    }
    LockRelease();
    if (r == Result::Argument && holder) {
        LOG_ERROR(TAG_GPU, GPU_BO,
                  "unlease refused (F2: handle=0x%llx belongs to another connection owner=%p caller=%p)\n",
                  (unsigned long long)handle, holder, owner);
    }
    return r;
}

#ifdef DAGU_GPU_KERNEL
/* 诊断/兼容入口：返回该 BO 的 owning descriptor（**不** retain；调用方只用它看长度/
 * 打印）。clientMemoryForType 必须走 `DescriptorForToken`（那里锁内 retain）。 */
Result A650BoArena::Descriptor(UINT64 handle, IOMemoryDescriptor **md, const VOID *owner)
{
    if (!handle || !md) return Result::Argument;
    IOMemoryDescriptor *ready = nullptr;
    BOOL denied = false, is_imported = false;
    const VOID *holder = nullptr;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (!OwnedByLocked(*ep, owner)) { denied = true; holder = ep->owner_client; }
        else if (ep->imported) is_imported = true;   /* 导入 BO 禁止走 clientMemoryForType */
        else ready = reinterpret_cast<IOMemoryDescriptor *>(ep->descriptor);
    }
    LockRelease();
    if (is_imported) return Result::Unsupported;
    if (denied) {
        LOG_ERROR(TAG_GPU, GPU_BO, "descriptor refused (F2): handle=0x%llx owner=%p caller=%p\n",
                    (unsigned long long)handle, holder, owner);
        return Result::Argument;
    }
    if (!ready) return Result::Argument;
    *md = ready;
    return Result::Ok;
}

/* `clientMemoryForType` 的唯一入口：token（= slot + 1）→ owning descriptor。
 * 三重门禁，缺一不可：
 *   ① OwnedByLocked —— 别的连接枚举 token 也拿不到；
 *   ② leases > 0     —— 只有真的持有 BoCpuMap 租约的调用方可映（"token 是什么"
 *                       不再是通行证，必须先在 BoCpuMap 里登记过）；
 *   ③ !unreleasable  —— 永不上交的 BO 不给映射。
 * `md->retain()` 在**锁内**做：返回后槽位可能被并发 Free 摘掉，引用已经把
 * descriptor 钉住（调用方用完必须 release()，引用计数平衡）。 */
Result A650BoArena::DescriptorForToken(UINT32 token, IOMemoryDescriptor **outMd,
                                       BOOL *outWriteCombined, const VOID *owner)
{
    if (!token || !outMd) return Result::Argument;
    *outMd = nullptr;
    if (outWriteCombined) *outWriteCombined = false;
    IOMemoryDescriptor *md = nullptr;
    BOOL wc = false;
    const VOID *holder = nullptr;
    BOOL denied = false;
    LockAcquire();
    if (token <= kMaxBo) {
        Entry &ep = entries_[token - 1];
        if (ep.handle && ep.token == token) {
            if (!OwnedByLocked(ep, owner)) {
                denied = true;
                holder = ep.owner_client;
            } else if (!ep.unreleasable && ep.leases > 0 && ep.descriptor) {
                md = reinterpret_cast<IOMemoryDescriptor *>(ep.descriptor);
                md->retain();
                wc = ep.write_combined;
            }
        }
    }
    LockRelease();
    if (denied && holder) {
        LOG_ERROR(TAG_GPU, GPU_BO,
                  "descriptor refused (F2: token=%u belongs to another connection owner=%p caller=%p)\n",
                  token, holder, owner);
    }
    if (!md) return Result::Argument;
    *outMd = md;
    if (outWriteCombined) *outWriteCombined = wc;
    return Result::Ok;
}

/* dropViews() 的取数口：本连接名下**有 descriptor** 的 BO 快照，每个都 retain()。
 * 调用方在锁外逐个 `removeMappingForDescriptor()` 拆用户映射，再 release()。
 * `*cursor` 是 entries_ 游标（首调用传 0），返回 0 表示取完。 */
UINT32 A650BoArena::SnapshotMappedDescriptors(const VOID *owner, IOMemoryDescriptor **outMds,
                                              UINT32 cap, UINT32 *cursor)
{
    if (!outMds || !cap) return 0;
    UINT32 at = cursor ? *cursor : 0;
    UINT32 n = 0;
    LockAcquire();
    for (; at < kMaxBo && n < cap; ++at) {
        Entry &e = entries_[at];
        if (!e.handle || !e.descriptor) continue;
        if (!OwnedByLocked(e, owner)) continue;
        IOMemoryDescriptor *md = reinterpret_cast<IOMemoryDescriptor *>(e.descriptor);
        md->retain();   /* 锁内 retain：返回后即使槽位被 Free 摘掉，引用仍然有效 */
        outMds[n++] = md;
    }
    LockRelease();
    if (cursor) *cursor = at;
    return n;
}
#endif

Result A650BoArena::SetMetadata(UINT64 handle, const char *text, UINT32 bytes, const VOID *owner)
{
    if (!handle || (!text && bytes)) return Result::Argument;
    if (bytes > kMetadataBytes) return Result::Argument;
    const VOID *holder = nullptr;
    BOOL ok = false;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) {
            for (UINT32 n = 0; n < bytes; n++) ep->metadata[n] = text[n];
            ep->metadata_bytes = bytes;
            ok = true;
        } else {
            holder = ep->owner_client;
        }
    }
    LockRelease();
    if (!ok && holder) {
        LOG_ERROR(TAG_GPU, GPU_BO, "set metadata refused (F2): handle=0x%llx owner=%p caller=%p\n",
                    (unsigned long long)handle, holder, owner);
    }
    return ok ? Result::Ok : Result::Argument;
}

Result A650BoArena::GetMetadata(UINT64 handle, char *text, UINT32 capacity, UINT32 *out_bytes,
                                const VOID *owner)
{
    if (!handle || !text || !out_bytes) return Result::Argument;
    const VOID *holder = nullptr;
    UINT32 n = 0;
    BOOL ok = false;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) {
            n = capacity < ep->metadata_bytes ? capacity : ep->metadata_bytes;
            for (UINT32 k = 0; k < n; k++) text[k] = ep->metadata[k];
            ok = true;
        } else {
            holder = ep->owner_client;
        }
    }
    LockRelease();
    if (!ok) {
        if (holder) {
            LOG_ERROR(TAG_GPU, GPU_BO, "get metadata refused (F2): handle=0x%llx owner=%p caller=%p\n",
                        (unsigned long long)handle, holder, owner);
        }
        return Result::Argument;
    }
    *out_bytes = n;
    return Result::Ok;
}

} // namespace dagu_gpu

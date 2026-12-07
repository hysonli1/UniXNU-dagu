/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650BoArena.h"
#include "A650SmmuPageTable.h"   /* GAP-10：leaf 编码只留一处（日志里也用它） */
#include "DebugUtil/DebugUtil.h"

#ifdef DAGU_GPU_KERNEL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <arm/caches_internal.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-volatile"
#include <kern/cpu_data.h>
#pragma clang diagnostic pop
extern "C" vm_offset_t phystokv(uint64_t pa);
extern "C" uint64_t gPhysBase, gPhysSize;   /* phystokv 覆盖的内核 DRAM 范围，范围外会 panic */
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

Result A650BoArena::Init(GpuSmmu *smmu)
{
    if (!smmu) return Result::Argument;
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
    return Result::Ok;
}

/* 在锁内按 handle 找条目。句柄是客户端给的 u64：这里整 64 位逐项比较，
 * 永不用 HandleSlot() 的结果做索引（旧代码那条路能拿到 0xFFFFFFFF 越界）。 */
A650BoArena::Entry *A650BoArena::SlotLocked(UINT64 handle)
{
    if (!handle) return nullptr;
    for (UINT32 i = 0; i < kMaxBo; i++) {
        if (entries_[i].handle == handle) return &entries_[i];
    }
    return nullptr;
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

VOID A650BoArena::MaintainEntryCache(const Entry &e)
{
    MaintainSpans(e.extents, e.extent_count, e.pa, e.bytes);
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
                          const VOID *owner, int pid)
{
    (void)contiguous;   /* GAP-09：物理连续不再是硬需求（快路径仍连续，慢路径拆段） */
    if (!smmu_ || !handle) return Result::Argument;
    /* 参数校验只有一个入口（ValidateAlloc），host 测试与设备路径走同一条判据。 */
    const Result valid = ValidateAlloc(size, align_log2);
    if (valid != Result::Ok) return valid;

    /* C4（crash-path-audit）：先把"用户映射已消失"的孤立 BO 回收掉，再找空槽。
     * 没有这一步，`ReleaseAllFor` 标记的 orphaned 条目永远不会被释放（Turnip 的
     * never_unmap 让映射长期存活，但进程退出后映射会被拆掉），128 槽最终耗尽。 */
    (void)ReapOrphans();

    /* ★ 字节数**原样**使用，绝不向上圆整：客户端请求 0x5000 就分配 0x5000。
     * R1 根因：这里原来按 0x4000 粒度圆整，把 Turnip 的 0x5000 静默变成 0x8000，
     * 而它的 VA 树只切走 0x5000，于是下一笔 BO 必然撞出 overlap=0x3000（fl34）。 */
    const UINT64 bytes = (UINT64)size;
    const UINT64 phys_align = 1ull << align_log2;   /* 12 ⇒ 4 KiB；区间已由 ValidateAlloc 限定在 12..24 */

#ifdef DAGU_GPU_KERNEL
    /* ---- 第一段：**锁外**把可能阻塞的东西全做掉 ----
     * IOMallocContiguous / IODeviceMemory::map / IOMemoryDescriptor 全都会睡眠，
     * 放在临界区里等于拿着锁睡。所以先拿到一个“未登记的临时 Entry”，再进锁找槽。 */
    Entry tmp{};
    IOMemoryMap *map = nullptr;
    BOOL fragmented = false;
    {
        IOPhysicalAddress phys = 0;
        /* 物理对齐按客户端要求推导，不再写死；官方只要求 4 KiB（NativeAdrenoUserClient.cpp:250）。 */
        void *raw = IOMallocContiguous((vm_size_t)bytes, (vm_size_t)phys_align, &phys);
        if (!raw) {
            /* ---- GAP-09 慢路径：连续物理拿不到，把同一字节数拆成多个物理段 ----
             * 真机证据（gen/bootlog/boot-fl05-20261204-0445/untagged-042729/msgbuf.txt）：
             *   2767/2770  213.812/213.845  found 0 pages（两次，靠 zone_gc 才在 213.921 成功）
             *   3278/3280  246.691/246.712  found 0 pages（之后没有任何 6 MiB alloc 成功）
             * 6 MiB BO 要 1536 页连续物理，内存压力下拿不到；失败会让客户端 vkCreateDevice
             * 拿到 OUT_OF_DEVICE_MEMORY，于是从不提交。 */
            /* C1：`bytes` 必须在 AllocFragmented 之前写进 Entry —— 它在内部调
             * BuildDescriptor()，而单段描述符是用 `e->bytes` 建的长度；此前把赋值放在
             * 调用之后，bytes 恰为 64 KiB/256 KiB/2 MiB 且快路径失败时，会得到一个
             * **长度为 0** 的 descriptor 并被永久缓存，客户端映射随即失效。 */
            tmp.bytes = (BYTES)bytes;
            /* handle 还没生成（要先在锁内占槽才知道 slot/generation），传 0 只影响日志。 */
            const Result fr = AllocFragmented(bytes, &tmp, 0);
            if (fr != Result::Ok) { tmp.bytes = 0; return fr; }
            fragmented = true;
        } else {
            /* 分配器的脏零行必须先清掉，否则脏行被驱逐时会把我们的写入覆盖成 0。 */
            flush_dcache64((addr64_t)phys, (unsigned)bytes, 1);
            IODeviceMemory *mem = IODeviceMemory::withRange((IOPhysicalAddress)phys, (IOByteCount)bytes);
            if (!mem) { IOFreeContiguous(raw, (vm_size_t)bytes); return Result::MemoryFailed; }
            map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
            mem->release();
            if (!map) { IOFreeContiguous(raw, (vm_size_t)bytes); return Result::MemoryFailed; }
            tmp.pa    = (UINT64)phys;
            tmp.bytes = (BYTES)bytes;
            tmp.raw   = raw;
            tmp.map   = map;
        }
    }

    /* ---- 第二段：持锁找空槽并登记（纯元数据）---- */
    LockAcquire();
    UINT32 slot = kMaxBo;
    for (UINT32 i = 0; i < kMaxBo; i++) {
        if (entries_[i].handle == 0) { slot = i; break; }
    }
    if (slot == kMaxBo) {
        LockRelease();
        /* 槽满：在锁外把刚分配的内存还回去（锁内绝不 IOFree）。 */
        if (fragmented) FreeExtents(&tmp);
        if (tmp.descriptor) reinterpret_cast<IOMemoryDescriptor *>(tmp.descriptor)->release();
        if (map) map->release();
        if (tmp.raw) IOFreeContiguous(tmp.raw, (vm_size_t)bytes);
        LOG_ERROR(TAG_GPU, GPU_BO, "alloc refused: all %u slots are in use (live=%u)\n",
                    kMaxBo, (UINT32)live_);
        return Result::MemoryFailed;   /* 槽位用完，明确失败不覆盖 */
    }
    Entry &e = entries_[slot];
    const UINT64 h = MakeHandle(slot, generations_[slot]);
    e = tmp;
    e.handle       = h;
    e.token        = slot + 1;          /* CPU 映射 token（slot + 1） */
    e.iova         = 0;                 /* 未映射：等客户端的 BoMap */
    e.owner_client = owner;             /* F2：归属在分配时就定下，客户端无法改写 */
    e.owner_pid    = pid;               /* 仅日志诊断 */
    e.busy         = false;
    e.pending_iova = 0;                 /* 未映射、也不在 Map 中：没有在途区间 */
    ++live_;
    LockRelease();

    *handle = h;
    LOG_VERBOSE(TAG_GPU, GPU_BO, "alloc handle=0x%llx pa=0x%llx bytes=0x%llx %s owner=%p pid=%d live=%u\n",
               (unsigned long long)e.handle, (unsigned long long)e.pa,
               (unsigned long long)e.bytes, fragmented ? "fragmented" : "contiguous",
               owner, pid, (UINT32)live_);
    return Result::Ok;
#else
    (void)bytes;
    (void)phys_align;
    (void)owner;
    (void)pid;
    return Result::Unsupported;   /* host 构建不分配物理内存 */
#endif
}

#ifndef DAGU_GPU_KERNEL
/* host 单测入口（设备构建不编译）：见头文件注释。故意不复用 Alloc —— 它在 host 上
 * 整段是 IOKit 代码，直接返回 Unsupported，测试就没有条目去驱动 Map 的并发判据了。
 * 这里只登记元数据：pa/raw/extents 全 0，不分配任何物理内存，也不假装能当 BO 用
 * 做 IOFree（host 的 Free 本身就不碰 IOKit）。 */
Result A650BoArena::SeedHostTestEntry(BYTES bytes, const VOID *owner, UINT64 *handle)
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
    e.busy         = false;
    e.pending_iova = 0;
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
    const UINT32 pages = (UINT32)(bytes / kPageSize);
    const UINT32 table_bytes = pages * (UINT32)sizeof(Extent);
    Extent *ext = reinterpret_cast<Extent *>(IOMalloc((vm_size_t)table_bytes));
    if (!ext) {
        (void)md->complete();
        md->release();
        setDiag(17, kIOReturnNoMemory);
        return Result::MemoryFailed;
    }

    UINT32 n = 0;
    for (UINT64 offset = 0; offset < bytes; offset += kPageSize) {
        IOByteCount segLen = 0;
        const addr64_t physical = md->getPhysicalSegment(
            (IOByteCount)offset, &segLen, kIOMemoryMapperNone);
        if (!physical || (physical & (kPageSize - 1)) || segLen < kPageSize ||
            physical >= pa_limit || kPageSize > pa_limit - physical) {
            LOG_ERROR(TAG_GPU, GPU_BO,
                        "import bad phys: offset=0x%llx pa=0x%llx segLen=0x%llx limit=0x%llx\n",
                        (unsigned long long)offset, (unsigned long long)physical,
                        (unsigned long long)segLen, (unsigned long long)pa_limit);
            IOFree(ext, (vm_size_t)table_bytes);
            (void)md->complete();
            md->release();
            setDiag(18, kIOReturnUnsupported);
            return Result::Unsupported;
        }
        if (n && (UINT64)physical == ext[n - 1].pa + (UINT64)ext[n - 1].bytes) {
            ext[n - 1].bytes += (UINT32)kPageSize;
        } else {
            ext[n].raw      = nullptr;   /* 导入页不由本驱动分配，FreeExtents 不得 IOFreeContiguous */
            ext[n].pa       = (UINT64)physical;
            ext[n].bytes    = (UINT32)kPageSize;
            ext[n].reserved = 0;
            ++n;
        }
    }

    Entry tmp{};
    tmp.pa         = ext[0].pa;
    tmp.bytes      = (BYTES)bytes;
    tmp.raw        = nullptr;
    tmp.map        = nullptr;            /* 导入 BO 不建内核 md->map() */
    tmp.descriptor = md;
    tmp.imported   = true;
    tmp.read_only  = read_only;
    tmp.prepared   = true;
    if (n == 1) {
        /* 单段连续物理：释放临时段表，后续 Map 直接走单段快路径。 */
        IOFree(ext, (vm_size_t)table_bytes);
        tmp.extents      = nullptr;
        tmp.extent_count = 0;
        tmp.extent_bytes = 0;
    } else {
        tmp.extents      = ext;
        tmp.extent_count = n;
        tmp.extent_bytes = table_bytes;
    }

    LockAcquire();
    UINT32 slot = kMaxBo;
    for (UINT32 i = 0; i < kMaxBo; i++) {
        if (entries_[i].handle == 0) { slot = i; break; }
    }
    if (slot == kMaxBo) {
        LockRelease();
        FreeExtents(&tmp);
        (void)md->complete();
        md->release();
        setDiag(19, kIOReturnNoResources);
        return Result::MemoryFailed;
    }
    if (generations_[slot] == 0) generations_[slot] = 1;
    const UINT64 h = MakeHandle(slot, generations_[slot]);
    Entry &e = entries_[slot];
    e = tmp;
    e.handle       = h;
    e.token        = 0;                  /* 导入 BO 不分配 cpuToken，禁止 BoCpuMap */
    e.iova         = 0;
    e.owner_client = owner;
    e.owner_pid    = pid;
    e.busy         = false;
    e.pending_iova = 0;                  /* 同上：导入 BO 同样从“不忙 / 无在途区间”开始 */
    ++live_;
    const UINT32 live_now = live_;
    LockRelease();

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
/* ---- GAP-09 慢路径：分段物理分配 ----
 * 块大小阶梯 2 MiB → 256 KiB → 64 KiB → 4 KiB，理由：
 *  - 2 MiB 命中时 6 MiB 只需 3 段，SMMU 也只 3 次 MapUnpriv，代价接近快路径；
 *  - 256 KiB / 64 KiB 覆盖“2 MiB 整块拿不到但仍有中等空闲”的压力区间；
 *  - 4 KiB 是兜底：kmem_alloc_contig(size=4096, max_pnum=0xfffff) 等价于
 *    “任意一枚 4 GiB 以下的空闲页”，仅在真的没有单页可用时才失败。
 * 每块仍用 IOMallocContiguous 拿连续物理，块内连续性由它保证。 */
namespace {
constexpr UINT64 kChunkBytes[] = { 2ull * 1024 * 1024, 256ull * 1024, 64ull * 1024, 4096ull };
constexpr UINT32 kChunkLevels = (UINT32)(sizeof(kChunkBytes) / sizeof(kChunkBytes[0]));
} // namespace

VOID A650BoArena::FreeExtents(Entry *e)
{
    if (!e || !e->extents) return;
    for (UINT32 i = 0; i < e->extent_count; i++) {
        if (e->extents[i].raw) {
            IOFreeContiguous(e->extents[i].raw, (vm_size_t)e->extents[i].bytes);
        }
    }
    /* IOFree 必须收到与 IOMalloc 相同的字节数（kheap 按原值记账/归还）。 */
    IOFree(e->extents, (vm_size_t)e->extent_bytes);
    e->extents = nullptr;
    e->extent_count = 0;
    e->extent_bytes = 0;
}

Result A650BoArena::BuildDescriptor(Entry *e)
{
    if (!e) return Result::Argument;
    if (e->descriptor) return Result::Ok;
    if (e->extent_count <= 1) {
        /* 单段（快路径，或慢路径只凑到一段）：沿用原来的方式。 */
        IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(
            (IOPhysicalAddress)e->pa, (IOByteCount)e->bytes, kIODirectionOutIn);
        if (!d) return Result::MemoryFailed;
        e->descriptor = d;
        return Result::Ok;
    }
    /* 多段：task=NULL ⇒ withAddressRanges 自己补 kIOMemoryTypePhysical64，与
     * withPhysicalAddress 走的是同一条路径，只是段数从 1 变成 N。它会把 ranges
     * **拷贝**一份（没传 kIOMemoryAsReference），所以临时数组传完就能释放。 */
    const UINT32 n = e->extent_count;
    const UINT32 range_bytes = n * (UINT32)sizeof(IOAddressRange);
    IOAddressRange *ranges = reinterpret_cast<IOAddressRange *>(IOMalloc((vm_size_t)range_bytes));
    if (!ranges) return Result::MemoryFailed;
    for (UINT32 i = 0; i < n; i++) {
        ranges[i].address = (mach_vm_address_t)e->extents[i].pa;
        ranges[i].length  = (mach_vm_size_t)e->extents[i].bytes;
    }
    IOMemoryDescriptor *d = IOMemoryDescriptor::withAddressRanges(
        ranges, n, kIODirectionOutIn, /* task */ nullptr);
    IOFree(ranges, (vm_size_t)range_bytes);
    if (!d) return Result::MemoryFailed;
    e->descriptor = d;
    return Result::Ok;
}

Result A650BoArena::AllocFragmented(BYTES bytes, Entry *e, UINT64 handle)
{
    if (!e || !bytes) return Result::Argument;
    /* 段表容量：最碎的拆法（全 4 KiB）所需页数，但不超过 kMaxExtents。 */
    const UINT32 pages = (UINT32)(bytes / kPageSize);
    const UINT32 cap = pages < kMaxExtents ? pages : kMaxExtents;
    if (!cap) return Result::MemoryFailed;

    const UINT32 table_bytes = cap * (UINT32)sizeof(Extent);
    Extent *ext = reinterpret_cast<Extent *>(IOMalloc((vm_size_t)table_bytes));
    if (!ext) {
        LOG_ERROR(TAG_GPU, GPU_BO, "fragmented alloc: extent table IOMalloc(0x%x) failed\n",
                    table_bytes);
        return Result::MemoryFailed;
    }

    UINT64 got = 0;
    UINT32 n = 0;
    UINT32 level = 0;               /* 当前允许的最大块；失败后只降不升 */
    while (got < bytes) {
        const UINT64 remaining = bytes - got;
        UINT32 pick = level;
        while (pick < kChunkLevels && kChunkBytes[pick] > remaining) pick++;
        /* bytes 已是 4 KiB 的倍数（Alloc 入口的 ValidateAlloc 保证），剩余量也一定是
         * 4 KiB 的倍数且 ≥ 4 KiB；段表容量
         * cap 已覆盖最碎拆法。两个 break 都是不变量被破坏时的保护，正常不会走到。 */
        if (pick >= kChunkLevels || n >= cap) break;

        IOPhysicalAddress phys = 0;
        void *raw = IOMallocContiguous((vm_size_t)kChunkBytes[pick], kPageSize, &phys);
        if (!raw) {
            if (pick + 1 >= kChunkLevels) break;      /* 4 KiB 也拿不到：只能放弃 */
            LOG_VERBOSE(TAG_GPU, GPU_BO,
                        "fragmented alloc: chunk 0x%llx unavailable (have 0x%llx/0x%llx), "
                        "degrade to 0x%llx\n",
                        (unsigned long long)kChunkBytes[pick], (unsigned long long)got,
                        (unsigned long long)bytes, (unsigned long long)kChunkBytes[pick + 1]);
            level = pick + 1;
            continue;
        }
        /* 与快路径同样的理由：分配器的脏零行必须清掉，否则驱逐时会覆盖我们的写入。 */
        flush_dcache64((addr64_t)phys, (unsigned)kChunkBytes[pick], 1);
        ext[n].raw      = raw;
        ext[n].pa       = (UINT64)phys;
        ext[n].bytes    = (UINT32)kChunkBytes[pick];
        ext[n].reserved = 0;
        ++n;
        got += kChunkBytes[pick];
    }

    if (got < bytes) {
        for (UINT32 i = 0; i < n; i++) {
            if (ext[i].raw) IOFreeContiguous(ext[i].raw, (vm_size_t)ext[i].bytes);
        }
        IOFree(ext, (vm_size_t)table_bytes);
        LOG_ERROR(TAG_GPU, GPU_BO,
                    "fragmented alloc failed: got 0x%llx of 0x%llx in %u extents (cap=%u)\n",
                    (unsigned long long)got, (unsigned long long)bytes, n, cap);
        return Result::MemoryFailed;
    }

    e->extents      = ext;
    e->extent_count = n;
    e->extent_bytes = table_bytes;
    e->pa           = ext[0].pa;   /* 只给日志/兼容看：真实布局在段表里 */
    e->raw          = nullptr;     /* 慢路径没有“一整块”，释放走 FreeExtents */

    if (BuildDescriptor(e) != Result::Ok) {
        LOG_ERROR(TAG_GPU, GPU_BO, "fragmented alloc: descriptor for %u extents failed\n", n);
        FreeExtents(e);
        return Result::MemoryFailed;
    }
    /* 用户态分片 BO 不建内核 md->map() 别名映射：IOMemoryMap 会 retain 父 descriptor，
     * 导致 md->getRetainCount() 永久 >= 2，触发 Free() 永久返回 kIOReturnBusy（fl51 实证）。
     * 内核自检只走 AllocMapped 连续块，不需要分片 BO 的内核 CPU 视图。 */
    e->map = nullptr;

    UINT32 largest = 0;
    for (UINT32 i = 0; i < n; i++) {
        if (ext[i].bytes > largest) largest = ext[i].bytes;
    }
    /* 真机判据：出现这行就是慢路径命中（快路径打的是“alloc ... pa=... bytes=...”）。 */
    LOG_VERBOSE(TAG_GPU, GPU_BO,
                "alloc handle=0x%llx bytes=0x%llx fragmented: %u extents (largest=0x%x)\n",
                (unsigned long long)handle, (unsigned long long)bytes, n, largest);
    /* 段数少时把每段打出来（判读用）；最碎的情况（上千段）会刷屏，不打印。 */
    if (n <= 8) {
        for (UINT32 i = 0; i < n; i++) {
            LOG_VERBOSE(TAG_GPU, GPU_BO, "  extent[%u] handle=0x%llx pa=0x%llx bytes=0x%x\n",
                       i, (unsigned long long)handle, (unsigned long long)ext[i].pa, ext[i].bytes);
        }
    }
    return Result::Ok;
}

Result A650BoArena::MapExtents(const Extent *segs, UINT32 count, UINT64 iova,
                               UINT32 writeback, UINT32 shareability)
{
    if (!segs || !count) return Result::Argument;
    UINT64 off = 0;
    for (UINT32 i = 0; i < count; i++) {
        const Extent &seg = segs[i];
        /* 段内物理连续，而 MapUnpriv 内部就是“按页加 0x1000 写 PTE”，所以一段一次调用
         * 就写满这一段的 page 个 PTE——不需要在 A650BoArena 里再写一遍逐页循环。 */
        const Result r = smmu_->MapUnprivAttrs(iova + off, seg.pa, seg.bytes, writeback, shareability);
        if (r != Result::Ok) {
            /* 已经建好的区间在 IOVA 上是连续的 [iova, iova+off)，一次 Unmap 全清，
             * 不留半截映射（客户端下次 BoMap 才不会撞上“already mapped”）。 */
            /* C3（crash-path-audit）：失败段内部**已经写进去的 PTE** 落在
             * [iova+off, iova+off+seg.bytes) 里，只回滚 [iova, iova+off) 会留下指向
             * 已释放物理页的有效叶子（页表级 UAF）。所以整段区间一起清。 */
            if (off + seg.bytes) smmu_->Unmap(iova, off + seg.bytes);
            LOG_ERROR(TAG_GPU, GPU_BO,
                        "map refused by smmu (r=%d, fragmented): iova=0x%llx "
                        "extent=%u/%u pa=0x%llx seg=0x%x mapped=0x%llx (rolled back)\n",
                        (int)r, (unsigned long long)iova,
                        i, count, (unsigned long long)seg.pa, seg.bytes,
                        (unsigned long long)off);
            return r;
        }
        off += seg.bytes;
    }
    return Result::Ok;
}
#endif   /* DAGU_GPU_KERNEL */

Result A650BoArena::AllocMapped(BYTES bytes, UINT64 *handle, UINT64 *iova)
{
    if (!bytes || !handle || !iova) return Result::Argument;
    UINT64 h = 0;
    Result r = Alloc(bytes, 12, true, &h);
    if (r != Result::Ok) return r;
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
                        UINT64 window_iova, BYTES window_bytes)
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
            /* 忙态（正在 Map）读它的目标起点，否则读已提交的 iova。
             * 不再按 owner 过滤：VA 空间是全设备共享的一张页表，别人连接的忙态
             * 照样可能撞上这次请求。旧代码对“别人的忙态”直接跳过（other = 0），
             * 那是一处漏判。 */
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
            r = MapExtents(segs, seg_count, iova, writeback, shareability);
        } else {
            LOG_ERROR(TAG_GPU, GPU_BO,
                        "map refused (extent copy OOM): handle=0x%llx extents=%u\n",
                        (unsigned long long)handle, seg_count);
            r = Result::MemoryFailed;
        }
    } else
#endif
    {
        r = smmu_->MapUnprivAttrs(iova, map_pa, me.bytes, writeback, shareability);
        if (r != Result::Ok) {
            /* 页表映射失败是这条链上最后一次"静默返回"：大 BO 会跨 2 MiB 块，
             * 而页表只预先分配了固定的 L3 槽位（A650SmmuPageTable::kL3Slots）。 */
            LOG_ERROR(TAG_GPU, GPU_BO,
                        "map refused by smmu (r=%d): handle=0x%llx iova=0x%llx pa=0x%llx "
                        "bytes=0x%llx wb=%u share=%u\n", (int)r, (unsigned long long)handle,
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
    LockAcquire();
    if (r == Result::Ok) {
        me.iova = iova;
    } else {
        me.needs_cache_maint = false;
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
    /* 两段式：锁内校验并把 iova 摘出来（同时清零，防止另一个线程在 SMMU 还没
     * 解除映射时把它当成“已解除”并复用该区间），锁外才调 smmu_->Unmap。
     * 注意“清 iova”不等于“区间已空闲”：PTE 也还在，直到锁外那次 Unmap 做完。
     * 所以这段时间必须继续占用区间：iova 置 0，起点挂在 `pending_iova` 上并置
     * `busy`，让并发 Map 的重叠检查把这段 VA 当成已占（否则它会往正在被拆的
     * 页表里建新 PTE，留下一半的假映射）。收尾在锁外 Unmap 完成后统一清。 */
    UINT64 iova = 0;
    BYTES bytes = 0;
    BOOL mismatch = false;
    const VOID *holder = nullptr;
    LockAcquire();
    Entry *ep = SlotLocked(handle);
    if (ep) {
        if (!OwnedByLocked(*ep, owner)) { mismatch = true; holder = ep->owner_client; }
        else if (ep->busy) { mismatch = true; }          /* 并发 map 中，别拆它的台 */
        else if (!ep->iova) { /* 没映射过：下面统一返回 Argument */ }
        else {
            if (ep->needs_cache_maint) {
                MaintainEntryCache(*ep);
                ep->needs_cache_maint = false;
            }
            iova = ep->iova;
            bytes = ep->bytes;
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
        return Result::Argument;
    }
    if (!iova) return Result::Argument;
    smmu_->Unmap(iova, bytes);
    /* 收尾：PTE 已拆完，区间真正释放。busy 期间 Free 会直接返回 Busy（ReleaseAllFor
     * 也会跳过它），所以槽位不可能被回收/复用，按句柄重查是安全的。 */
    LockAcquire();
    if (Entry *done = SlotLocked(handle)) {
        done->busy         = false;
        done->pending_iova = 0;
    }
    LockRelease();
    LOG_VERBOSE(TAG_GPU, GPU_BO, "unmap handle=0x%llx iova=0x%llx\n",
                (unsigned long long)handle, (unsigned long long)iova);
    return Result::Ok;
}

VOID A650BoArena::AcquireImportedWritesFor(const VOID *owner)
{
#ifdef DAGU_GPU_KERNEL
    if (!owner) return;
    /* 持 arena 的 IOLock（可睡眠互斥锁，非自旋锁）遍历本连接的可写非一致导入 BO
     * （如 backboardd 的 1-2 个 scanout IOSurface）：保证期间 extents 与 pinned 页不会被
     * 并发 Free() 释放或 unpin，且零堆分配。MaintainEntryCache 内部不调 IOKit/SMMU/日志，
     * 仅按 64 页分批关抢占执行 dc civac + dsb sy。 */
    LockAcquire();
    for (UINT32 i = 0; i < kMaxBo; ++i) {
        const Entry &e = entries_[i];
        if (!e.handle || e.owner_client != owner || !e.iova || e.busy || !e.needs_cache_maint) {
            continue;
        }
        MaintainEntryCache(e);
    }
    LockRelease();
#else
    (void)owner;
#endif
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
    for (UINT32 i = 0; i < kMaxBo; i++) {
        if (entries_[i].handle == handle) {
            entries_[i].owner_client = client;   /* nullptr = 内核内部缓冲（无归属） */
            entries_[i].owner_pid    = pid;      /* 仅日志诊断 */
            return;
        }
    }
}

/* F3：一次只摘一笔、解完锁再释放。
 * 旧实现是“持 entries_ 直接调 Free()”，而 Free 内部会 smmu_->Unmap（MMIO + 锁）
 * 与 IOFreeContiguous（阻塞）；而且它在遍历时改正在遍历的表。这里改成
 * “锁内找下一个属于该 owner 的句柄 → 解锱 → Free → 再来一轮”。 */
UINT32 A650BoArena::ReleaseAllFor(const void *client, int pid)
{
    /* 保护内核内部缓冲：`owner_client == nullptr` 的条目不属于任何用户连接，
     * 任何 `ReleaseAllFor(nullptr, …)` 都必须是无操作（不能用 pid 兜底）。 */
    if (!client) return 0;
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

        const Result r = Free(handle, client);   /* Free 内部会 Unmap + 释放描述符/映射/物理页 */
        if (r == Result::Busy) {
            /* 用户 PTE 还活着：只摘归属、做孤立标记，物理页留到下一次 Alloc 安全时回收。
             * 详见 devcreate-audit F1（不能就地 IOFreeContiguous，否则 UAF）。 */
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
                   "clientClose client=%p pid=%d released %u BO(s), deferred %u (user mapping alive), arena live=%u\n",
                   (const void *)client, pid, released, deferred, live_now);
    }
    return released;
}

/* 回收孤立 BO：只有 descriptor 的 retain 计数回到 1（仅我们持有的那份）时才安全释放。
 * 调用点：Alloc 入口（分配压力下自然回收）。同样“锁内取句柄、锁外 Free”。 */
UINT32 A650BoArena::ReapOrphans()
{
    UINT32 reaped = 0;
    for (;;) {
        UINT64 handle = 0;
        LockAcquire();
        for (UINT32 i = 0; i < kMaxBo; i++) {
            Entry &e = entries_[i];
            if (!e.handle || !e.orphaned || e.busy) continue;
            handle = e.handle;
            break;
        }
        LockRelease();
        if (!handle) break;
        if (Free(handle) == Result::Ok) { ++reaped; continue; }
        /* 还是 Busy（用户映射未消失）：把标记保留，等下一次 Alloc 再来；
         * 但要跳出循环，否则这里会一直转（Free 不会改变 orphaned）。 */
        LockAcquire();
        Entry *ep = SlotLocked(handle);
        if (ep) ep->orphaned = false;
        LockRelease();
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

/* ---- F3：两段式 Free ----
 * 锁内：校验归属/忙态、检查 descriptor retain、把整个 Entry **摘到局部副本**并把
 *       槽位清空（同时推进 generation）—— 这一步保证任何并发路径立刻看不到它，
 *       也保证**不会双释放**（旧实现是在释放**之后**才清槽，两次 Free 一模一样
 *       的句柄会各跑一遒 IOFreeContiguous → panic）。
 * 锁外：smmu_->Unmap / descriptor->release / IOFreeContiguous / LOG_*。 */
Result A650BoArena::Free(UINT64 handle, const VOID *owner)
{
    if (!handle) return Result::Argument;
    BOOL mismatch = false, busy = false;
    const VOID *holder = nullptr;
    Entry taken{};
    LockAcquire();
    Entry *ep = SlotLocked(handle);
    if (!ep) { LockRelease(); return Result::Argument; }
    if (!OwnedByLocked(*ep, owner)) { mismatch = true; holder = ep->owner_client; }
    else if (ep->busy) { busy = true; }
    else {
#ifdef DAGU_GPU_KERNEL
        /* F1 防护：descriptor 的 retain 计数 > 1 说明**用户态还有 IOConnectMapMemory64 映射**
         * 指着这块物理内存。此时释放物理页会让那些 PTE 悬空（UAF）。返回 Busy 让调用方
         * （ReleaseAllFor）改为"孤立"而不是释放。
         * 导入 BO 从不交出 descriptor 给 clientMemoryForType，必须立即 complete + release。 */
        if (ep->descriptor && !ep->imported) {
            IOMemoryDescriptor *md = reinterpret_cast<IOMemoryDescriptor *>(ep->descriptor);
            if (md->getRetainCount() > 1) {
                /* 用户态还有 IOConnectMapMemory64 映射指着这块物理内存 ⇒ 现在释放会 UAF，
                 * 但**必须立刻把 GPU 侧的 iova 交还**。
                 *
                 * 为什么必须交还：客户端（Turnip）已经 Free 了这个 BO，它的 VA 分配器会认为
                 * 那段地址可重用；若我们在 arena 里留着 iova，下一个同地址（或重叠区间）的
                 * BoMap 会被重叠检查拒成 BadArgument —— 真机 fl27 就是这样：
                 *   map refused (overlaps BO handle=0x100000001: [0x70000000,+0x8000)
                 *                 vs requested [0x70005000,+0x20000))
                 * 之后客户端在 789ms 后关闭连接并复位。
                 *
                 * 拆开"解除映射"与"释放内存"两件事：地址现在归还（iova 在锁内置 0，
                 * SMMU Unmap 放到锁外），内存等映射消失后再释放。 */
                const UINT64 unmapped_iova = ep->iova;
                const BYTES unmapped_bytes = ep->bytes;
                ep->iova = 0;
                LockRelease();
                if (unmapped_iova) {
                    smmu_->Unmap(unmapped_iova, unmapped_bytes);
                    LOG_DEBUG(TAG_GPU, GPU_BO,
                                "free deferred (user mapping alive): released iova=0x%llx of "
                                "handle=0x%llx, memory kept\n",
                                (unsigned long long)unmapped_iova, (unsigned long long)handle);
                }
                return Result::Busy;
            }
        }
#endif
        /* 摘槽：之后任何并发路径都看不到这笔 BO，所以不可能双释放。 */
        taken = *ep;
        const UINT32 slot = (UINT32)(ep - entries_);
        if (++generations_[slot] == 0) generations_[slot] = 1;   /* generation 0 保留给"空槽" */
        /* 整条清空：handle/iova/bytes 以外，`busy` 与 `pending_iova` 也一并归零
         * （Entry{} 的默认成员初始化）——否则下一个抢占该槽的 BO 会带着“在途区间”。 */
        *ep = Entry{};
        if (live_) --live_;
    }
    const UINT32 live_now = live_;
    LockRelease();

    if (mismatch) {
        LOG_ERROR(TAG_GPU, GPU_BO,
                    "free refused (F2: handle=0x%llx belongs to another connection owner=%p caller=%p)\n",
                    (unsigned long long)handle, holder, owner);
        return Result::Argument;
    }
    if (busy) {
        LOG_ERROR(TAG_GPU, GPU_BO, "free refused (concurrent map in flight): handle=0x%llx\n",
                    (unsigned long long)handle);
        return Result::Busy;
    }

    /* ---- 锁外：所有可能阻塞 / 重新进入本类的动作 ----
     * taken 是槽位的**局部副本**（槽位已在锁内清空），所以这里怎么释放都不会
     * 碰到共享元数据；FreeExtents 要回写 extent 字段，也只是写这份副本。 */
    if (taken.iova) {
        if (taken.needs_cache_maint) MaintainEntryCache(taken);
        smmu_->Unmap(taken.iova, taken.bytes);   /* 释放前先把映射摘掉 */
    }
#ifdef DAGU_GPU_KERNEL
    if (taken.map) reinterpret_cast<IOMemoryMap *>(taken.map)->release();
    if (taken.descriptor) {
        IOMemoryDescriptor *md = reinterpret_cast<IOMemoryDescriptor *>(taken.descriptor);
        if (taken.imported && taken.prepared) (void)md->complete();
        md->release();
    }
    FreeExtents(&taken);   /* GAP-09 / BoImport：自有段释放页+段表；导入段 raw=null 只释段表 */
    if (taken.raw) IOFreeContiguous(taken.raw, (vm_size_t)taken.bytes);
#endif
    LOG_VERBOSE(TAG_GPU, GPU_BO, "free handle=0x%llx iova=0x%llx bytes=0x%llx live=%u\n",
               (unsigned long long)handle, (unsigned long long)taken.iova,
               (unsigned long long)taken.bytes, live_now);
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
    void *map = nullptr;
    BYTES got = 0;
    BOOL ok = false;
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (OwnedByLocked(*ep, owner)) {
            map = ep->map;
            got = ep->bytes;
            ok = (map != nullptr);
        }
    }
    LockRelease();
    if (!ok) return map ? Result::Argument : Result::MemoryFailed;
    /* getVirtualAddress() 只是读描述符里的缓存值，不会阻塞，留在锁外也无所谓。 */
    *cpu = (void *)reinterpret_cast<IOMemoryMap *>(map)->getVirtualAddress();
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

#ifdef DAGU_GPU_KERNEL
Result A650BoArena::Descriptor(UINT64 handle, IOMemoryDescriptor **md, const VOID *owner)
{
    if (!handle || !md) return Result::Argument;
    IOMemoryDescriptor *ready = nullptr;
    BOOL build = false, denied = false, is_imported = false;
    Entry snapshot{};
    LockAcquire();
    if (Entry *ep = SlotLocked(handle)) {
        if (!OwnedByLocked(*ep, owner)) denied = true;
        else if (ep->imported) is_imported = true;   /* 导入 BO 禁止走 BoCpuMap / clientMemoryForType */
        else if (ep->descriptor) ready = reinterpret_cast<IOMemoryDescriptor *>(ep->descriptor);
        else if (ep->busy) build = false;   /* 正在 map：描述符不变，不必建 */
        else {
            /* 快路径（单段）→ withPhysicalAddress；慢路径（多段）→ withAddressRanges。
             * 两路都只建一次并缓到 Free：IOConnectUnmapMemory64 会再次调
             * clientMemoryForType，只有同一份描述符的映射才被它 unmap（见 F1）。
             * 建描述符会分配内存（可能睡眠），所以先拷一份元数据，锁外建。 */
            snapshot = *ep;
            snapshot.extents = ep->extents;   /* 段表是稳定的（只有 Free 会动它） */
            build = true;
        }
    }
    LockRelease();
    if (is_imported) return Result::Unsupported;
    if (denied) {
        LOG_ERROR(TAG_GPU, GPU_BO, "descriptor refused (F2): handle=0x%llx caller=%p\n",
                    (unsigned long long)handle, owner);
        return Result::Argument;
    }
    if (ready) { *md = ready; return Result::Ok; }
    if (!build) return Result::Argument;

    const Result r = BuildDescriptor(&snapshot);
    if (r != Result::Ok) return r;
    IOMemoryDescriptor *made = reinterpret_cast<IOMemoryDescriptor *>(snapshot.descriptor);
    /* 锁内发布：如果别人先建好了，丢掉我们这一份（回到首次调用时描述的“只建一次”）。 */
    LockAcquire();
    Entry *ep = SlotLocked(handle);
    if (!ep || ep->owner_client != snapshot.owner_client || ep->handle != snapshot.handle) {
        LockRelease();
        if (made) made->release();
        return Result::Argument;
    }
    if (ep->descriptor) {
        IOMemoryDescriptor *existing = reinterpret_cast<IOMemoryDescriptor *>(ep->descriptor);
        LockRelease();
        if (made) made->release();
        *md = existing;
        return Result::Ok;
    }
    ep->descriptor = made;
    LockRelease();
    *md = made;
    return Result::Ok;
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

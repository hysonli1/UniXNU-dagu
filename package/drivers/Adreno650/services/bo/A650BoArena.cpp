/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650BoArena —— BO 竞技场（Phase 3 拆分后的核心 TU）。
 *
 * 本文件：lock / Init / SlotLocked / 归属判定 / BuildSpans / Alloc / Import /
 *         WalkPages / BuildOwned / Map(Extents) / AllocMapped / HandleForToken /
 *         Unmap / VmOf / PaOf / ReleaseAllFor / ReapOrphans / Free / Lookup(Many) /
 *         IsImported / IsReadOnly / CpuToken / Mapping / Lease / Unlease /
 *         Descriptor(ForToken) / SnapshotMappedDescriptors / Set·GetMetadata。
 *
 * cache 维护那一半（MaintainSpans / MaintainSpansRange / MaintainEntryCache、
 * care 索引 CareAdd·CareRemove、AcquireImportedWritesFor、Publish/AcquireImportedScoped、
 * SurfaceGen / CacheMaintStats / Seed-Skip）在 A650BoCache.cpp。
 *
 * 两个编译单元共享 A650BoArena.h 里的同一份私有成员声明（MaintainSpans 等本来就是
 * `static` 私有成员），因此拆分是纯搬迁：没有新增跨文件契约、没有新的全局对象、
 * 没有静态构造器，运行期行为与拆分前逐字一致。 */
#include "A650BoArena.h"
#include "A650SmmuPageTable.h"   /* GAP-10：leaf 编码只留一处（日志里也用它） */
#include "debug/DebugUtil.h"
#include "debug/DebugTrace.h"   /* TRACE_SPAN_BEGIN/END：BO 热路径的机读时序 */

#ifdef DAGU_GPU_KERNEL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/task.h>            /* kernel_task（Contig 背衬的物理掩码分配） */
#include <vm/memory_types.h>     /* VM_MEM_NOT_CACHEABLE（v119 owner_uncached 判据） */
/* ---- v119：页缓存属性探测的两个内核符号（原型与上游 Adreno740/NativeAdrenoCpu.cpp:12-15
 * 逐字同源）。故意**不** include <vm/pmap.h>：那份 KPI 头会拖进 machine/pmap.h、
 * kern/trustcache.h 与 TrustedExecutionMonitor/API.h，和本 TU 的 IOKit 头互相污染。
 *
 * 与 EXPORT_HDRS 的逐字核对（out/dagu/ipados-17.7.11-21H461/dagu/tree/build/xnu/
 * ios-obj/EXPORT_HDRS/）：
 *   - osfmk/vm/pmap.h:355        `extern unsigned int (pmap_cache_attributes)(ppnum_t pn);`
 *   - osfmk/mach/vm_types.h:71   `typedef uint32_t ppnum_t __kernel_ptr_semantics;`
 *   - pmap.o（nm -m）：`_pmap_valid_address` / `_pmap_cache_attributes` 都是
 *     external __TEXT 定义，返回 boolean_t == int（mach/boolean.h）。
 * ⇒ 形参写 `unsigned int`、返回值写 `int`，与 `ppnum_t`（uint32_t ≡ unsigned int）
 *   和 `boolean_t`（≡ int）**完全同型**，因此不可能出现同符号不同声明的 overload
 *   冲突；这与 A650BoCache.cpp:34 对 `PE_parse_boot_argn` 的处理是同一条理由
 *   （老写法用 BOOL/UINT32 才真的会撞）。 */
extern "C" int pmap_valid_address(uint64_t physical);
extern "C" unsigned int pmap_cache_attributes(unsigned int pn);
/* `dagu-gpu-uncached-gate` 的读取入口，签名与 pexpert/pexpert.h 官方声明逐字同型
 * （boolean_t 就是 int）—— 与 A650BoCache.cpp:34 的同一段说明一致。 */
extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
#endif

namespace dagu_gpu {
namespace {
constexpr UINT64 kPageSize = 0x1000;   /* 4 KiB —— 本内核 ARM_PGBYTES=4096（R1 证据，见 PLAN §3.2）*/

/* handle = (generation << 32) | (slot + 1)：非零、可校验、slot 复用时旧句柄失效。 */
[[maybe_unused]] UINT64 MakeHandle(UINT32 slot, UINT32 generation)
{
    return ((UINT64)generation << 32) | (UINT64)(slot + 1);
}
/* 不再提供 HandleSlot(handle) → entries_ 索引这条路径：对任意 u64 它都能算出
 * 0xFFFFFFFF 这类值，是 GAP-01 越界访问的来源。所有查找一律走 SlotLocked()
 * 的整 64 位比较。 */
} // namespace

/* ============================================================================
 * v119：`owner_uncached` —— 移植上游 Adreno740 的 NativeAdrenoPagesUncached 判据
 *
 * 症状：16 MiB 非可缓存扫描面（imported && 可写 && writeback == 0）每帧在
 * CacheMaintPub / CacheMaintAcq 里白扫 4000 页 ≈ 1.56 ms。这类页在 pmap 里本来
 * 就是 write-combined（带 VM_MEM_NOT_CACHEABLE），`dc civac` 对它们没有任何东西
 * 可维护 —— 上游 Adreno740 正是靠 `NativeAdrenoPagesUncached()`
 * （drivers/Adreno740/NativeAdrenoCpu.cpp:28-41）把这种 BO 整个排除在维护之外。
 *
 * 判据（与上游逐字同构 + fail-closed）：**只要有一页可缓存，整笔 BO 照旧维护**；
 * 只有每 4 KiB 页都非可缓存（或落在内核 DRAM 之外 —— 设备/固件帧缓冲，那本身就
 * 不经过 CPU cache）才允许跳过。代价是每笔导入 BO 在 Map 时锁外做一次
 * 页数×pmap 查表（BO 通常只 Map 一次），换来每帧省掉同样页数的 `dc civac`。
 *
 * 回退开关：`dagu-gpu-uncached-gate`（默认 1）。=0 时**连探测都不做**，行为与
 * v118 逐字一致（不需要重新编译）。
 * ==========================================================================*/
namespace {
/* POD + 常量初始化 ⇒ 不产生任何 __GLOBAL__sub_I_ 静态构造器（v119 硬红线）。 */
BOOL  gUncachedGate      = true;
UINT8 gUncachedGateKnown = 0;
#ifdef DAGU_GPU_KERNEL
/* 首次大面诊断的原子门闩：一次开机只打 1 行，绝不逐帧刷 msgbuf。 */
UINT32 gV119Logged = 0;
#else
/* host 单测钩子：内核分支里 `pmap_valid_address` + `pmap_cache_attributes` 两件事
 * 压成一个调用 —— 返回 true 表示"这页归内核 DRAM 管"，并填 `*attr_out`；返回 false
 * 表示"在内核管辖之外"（设备/固件帧缓冲），探测函数跳过它。
 * 默认 nullptr ⇒ 探测函数立刻返回 false（= 全部当可缓存）⇒ 既有 70+ 个 host 用例的
 * `needs_cache_maint` 语义**一字不改**（v118 零回归）。 */
BOOL (*gPagesUncachedHook)(UINT64 pa, UINT64 bytes, UINT32 *attr_out) = nullptr;
#endif
/* 「非可缓存」的 WIMG 位。内核构建直接用 KPI 宏；host 构建没有 osfmk 头
 * （<machine/memory_types.h> 不在这条 include 路径上），照抄
 * EXPORT_HDRS/osfmk/vm/memory_types.h:37 的字面值 —— 这一位必须与内核逐位一致。
 * 注意本仓库的 common/types.h 不提供 TRUE/FALSE（只有 qcom 头里有），所以布尔
 * 一律写 true/false，两态构建同源。 */
#ifdef DAGU_GPU_KERNEL
constexpr UINT32 kWimgNotCacheable = (UINT32)VM_MEM_NOT_CACHEABLE;
#else
constexpr UINT32 kWimgNotCacheable = 0x4u;   /* VM_MEM_NOT_CACHEABLE */
#endif

/* `dagu-gpu-uncached-gate`（默认 1）。与 KeepCleanTagEnabled() 同型：首次读
 * boot-arg 后缓存结论；host 侧只由 UncachedGateSetForTest() 注入。 */
BOOL UncachedGateEnabled()
{
    if (!gUncachedGateKnown) {
#ifdef DAGU_GPU_KERNEL
        INT32 want = 1;
        if (PE_parse_boot_argn("dagu-gpu-uncached-gate", &want, sizeof(want))) {
            gUncachedGate = (want != 0);
        }
#endif
        gUncachedGateKnown = 1;
    }
    return gUncachedGate;
}

/* 物理段表 → "全部 4 KiB 页都非可缓存"。返回 true 才允许跳过 cache 维护。
 * `*sample_attr_out`（可空）：首个看到的 attr；提前返回 false 时写的是**那一页**
 * 的 attr —— 只服务 v119 的那一行诊断日志。 */
BOOL ExtentsPagesUncached(const A650BoArena::Extent *extents, UINT32 count,
                          UINT32 *sample_attr_out)
{
    if (sample_attr_out) *sample_attr_out = 0;
    if (!extents || !count) return false;   /* 没有段表 = 判断不了 = 保守维护 */
    UINT32 sample = 0;
    for (UINT32 i = 0; i < count; ++i) {
        const UINT64 base = extents[i].pa;
        const UINT64 bytes = (UINT64)extents[i].bytes;
        for (UINT64 off = 0; off < bytes; off += kPageSize) {
            const UINT64 pa = base + off;
            UINT32 attr = 0;
#ifdef DAGU_GPU_KERNEL
            /* 设备/固件帧缓冲不在内核 DRAM 管辖内，本身非可缓存，跳过 —— 与上游
             * NativeAdrenoCpu.cpp:38 的 `if(!kernelPage(page))continue;` 逐字一致。 */
            if (!pmap_valid_address(pa)) continue;
            attr = (UINT32)pmap_cache_attributes((unsigned int)(pa >> 12));
#else
            if (!gPagesUncachedHook) return false;   /* 无钩子：一律按可缓存（保守） */
            if (!gPagesUncachedHook(pa, (UINT64)kPageSize, &attr)) continue;
#endif
            if (!sample) sample = attr;
            if (!(attr & kWimgNotCacheable)) {
                /* fail-closed：哪怕只有 1 页可缓存，整笔 BO 照旧维护。 */
                if (sample_attr_out) *sample_attr_out = attr;
                return false;
            }
        }
    }
    if (sample_attr_out) *sample_attr_out = sample;
    return true;
}
} // namespace

#ifndef DAGU_GPU_KERNEL
/* host 单测专用入口（设备构建不编译）：注入页属性钩子 / 强制开关。
 * 设备上两者分别只由 pmap 与 boot-arg 决定。产品代码不得调用。 */
VOID PagesUncachedSetForTest(BOOL (*fn)(UINT64 pa, UINT64 bytes, UINT32 *attr_out))
{
    gPagesUncachedHook = fn;
}
VOID UncachedGateSetForTest(INT32 on)
{
    gUncachedGate = (on != 0);
    gUncachedGateKnown = 1;
}
#endif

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

        e.mapped       = false;              /* v120：新条目从未映射 */
        e.free_fence   = 0;                  /* v120：新条目没有待退休 fence */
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

    e.mapped       = false;
    e.free_fence   = 0;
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

    e.mapped       = false;
    e.free_fence   = 0;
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
        if (OwnedByLocked(entries_[i], owner)) {
            entries_[i].free_fence = 0u;   /* v121：合法 token 查询即 revive */
            found = entries_[i].handle;
        }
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
    /* v121：free_fence != 0 只说明此前一次 BoFree 还没等到围栏，BO 仍是活对象、并未
     * 释放（Turnip 的 darwin_cache_evict 收到 Busy 后按 "VK_NOT_READY keeps it"
     * 把它留在 retire->cache[] 里继续复用）。客户端此时重新 BoMap 就是合法复用：
     * 必须放行并在 Map 成功提交时清掉 free_fence（revive），绝不能拒成 Busy ——
     * 否则 tu_bo_map 得到 VK_ERROR_MEMORY_MAP_FAILED，release 构建随后写
     * cs->cur == NULL → backboardd SIGSEGV（实机 t=633.599s）。
     * 这里只放行；清零放在第三段成功提交时（Map 失败不能撤销 pending-free）。 */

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
    /* v119：`base_` = v118 及以前的原判据。是否再被 owner_uncached 免掉维护，要等
     * 锁外那次页属性探测（见下面「第二段」之前的 v119 段）定下来。这里先按原判据
     * 登记，让在途窗口内的对外语义与 v118 逐字一致，第三步锁内再用最终值覆盖。 */
    const bool base_needs_maint =
        me.imported && !me.read_only && ((permissions & 2u) != 0) && (writeback == 0);
    me.busy              = true;
    me.pending_iova      = iova;
    me.vm_id             = vm_id;   /* Unmap/Free 必须按同一 VM 拆表 */
    me.writeback         = writeback;
    me.shareability      = shareability;
    me.needs_cache_maint = base_needs_maint;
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

    /* ---- v119：owner_uncached 探测（**锁外**）----
     * 只探 `base_needs_maint` 为真的 BO：其余 BO 本来就不做维护，探测纯属浪费。
     *
     * 锁粒度（绝不用 4000 次 pmap 查表拉长 lock_ 持锁时间）：
     *   - `WalkPages` 在 Import 阶段就完成了、而且本来就在**锁外**；段表落进 Entry
     *     之后不再变化（A650BoArena::WalkPages，本文件 :520）；
     *   - 这里读 `me.extents` / `me.pa` / `me.bytes` 与既有代码在锁外读
     *     `me.bytes` 调 `smmu_->MapUnprivAttrsVm(...)` 是**同一套前提**：第一步已在
     *     锁内置位 `me.busy`，Free/Unmap 在 busy 期间一律返回 Busy，所以段表与
     *     descriptor 都不可能被释放（这正是 v116 `maint_pins` 之外的另一条钉子）。 */
    const BOOL gate_on = UncachedGateEnabled();
    BOOL  owner_uncached = false;
    UINT32 sample_attr = 0;
    if (base_needs_maint && gate_on) {
        Extent one{};
        const Extent *scan = nullptr;
        UINT32 scan_count = 0;
        if (me.extents && me.extent_count) {
            scan = me.extents;
            scan_count = me.extent_count;
        } else if (me.pa && me.bytes <= (BYTES)0xFFFFFFFFull) {
            /* 单段 BO：extents == nullptr，用 pa/bytes 造一段（与下面
             * `MaintainSpans(nullptr, 0, map_pa, bo_bytes)` 的单段路径同源）。
             * me.bytes 超出 Extent::bytes 的 32 位宽度时不做快路径 —— 截断会少
             * 扫页 ⇒ 可能误判"全部非可缓存"，那种 BO 一律按保守路径维护。 */
            one.pa = me.pa;
            one.bytes = (UINT32)me.bytes;
            scan = &one;
            scan_count = 1;
        }
        owner_uncached = ExtentsPagesUncached(scan, scan_count, &sample_attr);
    }
    /* fail-closed 的最终判据：只有「开关开 且 整笔 BO 每页都非可缓存」才免维护。 */
    const bool do_maint = base_needs_maint && !(gate_on && (owner_uncached != false));
#ifdef DAGU_GPU_KERNEL
    /* 首次大面诊断：一次开机只打 1 行（>= 1000 页 = 4 MiB 以上的"大面"）。用原子 CAS
     * 做门闩，只服务二分，不在每帧路径上留任何分支代价。 */
    if (base_needs_maint && bo_bytes >= (UINT64)kPageSize * 1000u) {
        UINT32 expected = 0;
        if (__atomic_compare_exchange_n(&gV119Logged, &expected, 1u, false, __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED)) {
            LOG_INFO(TAG_GPU, GPU_BO,
                     "v119 uncached-gate: gate=%u owner_uncached=%u pages=%u attr=0x%x "
                     "needs_maint=%u\n",
                     (unsigned)(gate_on ? 1u : 0u),
                     (unsigned)((owner_uncached != false) ? 1u : 0u),
                     (unsigned)((UINT32)((UINT64)bo_bytes / kPageSize)),
                     (unsigned)sample_attr, (unsigned)(do_maint ? 1u : 0u));
        }
    }
#endif

    /* ---- 第二段：锁外清刷非一致可写导入 BO + 做 SMMU 映射（GAP-10：叶子带 wb/share）---- */
    Result r = Result::Ok;
#ifdef DAGU_GPU_KERNEL
    /* 可写非一致导入 BO（如 scanout IOSurface）：在 GPU 见到映射前先 dc civac 清刷 CPU
     * 残留脏零/脏行到 DRAM，防止后续 CPU 缓存行逐出覆盖 GPU 写入。 */
    if (do_maint) {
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
    me.owner_uncached = (owner_uncached != false);
    if (r == Result::Ok) {
        me.iova = iova;

        me.mapped = true;   /* v120：一旦成功映射过，之后释放必须等本 BO 的 free_fence */
        me.free_fence = 0u; /* v121：成功复用即 revive（撤销之前 BoFree 锁存的待释放标记） */
        /* P0：映射成功且需要 cache 维护 ⇒ 登记进 care 索引（AcquireImportedWritesFor
         * 之后只扫这几个槽，不再 O(kMaxBo) 扫全表）。busy 在锁内置位期间 Free 一律
         * 返回 Busy，所以这里 me 一定还是同一个 BO。 */
        /* v119：这里写的是**最终**判据（base 判据 + gate + owner_uncached），和
         * 上面锁外那段 MaintainSpans 用的是同一个 `do_maint`，两处绝不会分叉。 */
        me.needs_cache_maint = do_maint;
        if (do_maint) {
            CareAddLocked(me_slot);
        } else {
            /* gate 判成免维护 ⇒ 绝不在册：care_ 是 Publish/Acquire（含全量回退路径）
             * 唯一的入口，不登记就等于这笔 BO 对整个维护体系不存在。 */
            CareRemoveLocked(me_slot);
        }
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
        if (OwnedByLocked(*ep, owner)) {
            ep->free_fence = 0u;   /* v121：客户端查询即 revive */
            vm = ep->vm_id;
        }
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
            ep->free_fence = 0u;   /* v121：客户端查询即 revive */
            /* 多段 BO 取第一段：只给"整块连续"的内核缓冲（AllocMapped）用，
             * 那些条目 extents == nullptr、pa 就是整块基址。 */
            *pa = (ep->extents && ep->extent_count) ? ep->extents[0].pa : ep->pa;
            r = Result::Ok;
        }
    }
    LockRelease();
    return r;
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

/* ---- v120（Wave 3-T1）：BoFree 的零阻塞 fence 判定 + per-BO 锁存 ----
 * 真机 trace 中 BoFree 257–395 ms 的尖峰来自 100 ms WaitFenceTimeout 阻塞 Turnip
 * 的 retire->lock 连带拖慢 BoAlloc。Turnip 的 darwin_release_native 明确处理
 * kIOReturnBusy → VK_NOT_READY 并在下一轮 sweep 重试；唯一另一处调用方
 * darwin_map_failure 只释放从未映射的 BO（mapped == false），可以立刻放行。
 * 本函数只做锁内纯元数据判定，绝不等待、绝不拆表。 */
Result A650BoArena::CheckOrLatchFree(UINT64 handle, const VOID *owner, UINT32 clientLastFence,
                                    BOOL fenceKnown, UINT32 retiredFence, UINT32 *outNeedFence)
{
    if (outNeedFence) *outNeedFence = 0;
    if (!handle) return Result::Argument;
    LockAcquire();
    Entry *ep = SlotLocked(handle);
    if (!ep || !OwnedByLocked(*ep, owner)) {
        LockRelease();
        return Result::Argument;
    }
    Entry &e = *ep;
    /* 从未映射：GPU 不可能访问过它（darwin_map_failure 的新建 BO）→ 直接放行。 */
    if (!e.mapped) {
        LockRelease();
        return Result::Ok;
    }
    /* 本连接没有在途提交，且也没有锁存过 fence：无需等待。 */
    if (clientLastFence == 0u && e.free_fence == 0u) {
        LockRelease();
        return Result::Ok;
    }
    /* 已锁存的 free_fence 优先：后续帧把 clientLastFence 推高也不能改变本 BO 的闸门。 */
    const UINT32 need = (e.free_fence != 0u) ? e.free_fence : clientLastFence;
    if (outNeedFence) *outNeedFence = need;
    if (fenceKnown && retiredFence >= need) {
        LockRelease();
        return Result::Ok;
    }
    /* GPU 尚未退休到 need：首次判定时锁存 clientLastFence（只锁存一次，绝不被覆盖）。 */
    if (e.free_fence == 0u) {
        e.free_fence = clientLastFence;
    }
    LockRelease();
    return Result::Busy;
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
            ep->free_fence = 0u;   /* v121：查询即 revive（BO 仍是活对象） */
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
    /* v121：整批校验通过才 revive（失败的 Submit 不算合法复用）。 */
    if (r == Result::Ok) {
        for (UINT32 i = 0; i < count; ++i) {
            if (Entry *ep = SlotLocked(bufs[i].handle)) ep->free_fence = 0u;
        }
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
        if (OwnedByLocked(*ep, owner)) {
            ep->free_fence = 0u;   /* v121：客户端查询即 revive */
            imported = ep->imported;
        }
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
        if (OwnedByLocked(*ep, owner)) {
            ep->free_fence = 0u;   /* v121：客户端查询即 revive */
            ro = ep->read_only;
        }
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
            else {
                ep->free_fence = 0u;   /* v121：合法查询即 revive */
                got = ep->token;
                ok = true;
            }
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
                /* v121：成功取到内核 CPU 视图也算合法复用 → revive（仅在 va 非空时）。 */
                if (va) ep->free_fence = 0u;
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
        /* v121：pending-free（free_fence != 0）的 BO 仍是活对象；BoCpuMap 成功即
         * 说明客户端在合法复用，撤销待释放标记，不能拒成 Busy（否则 Turnip
         * tu_bo_map 拿 VK_ERROR_MEMORY_MAP_FAILED → backboardd SIGSEGV）。 */
        ep->free_fence = 0u;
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

/* v121：DescriptorForToken 的纯元数据门禁（归属 / token / 租约 / unreleasable）。
 * 调用方须持锁。成功时 revive（清 free_fence），把 slot 写进 `*outSlot`；调用方再
 * 在锁内取 descriptor 并 retain。v120 把 free_fence != 0 拒成 Busy 的语义已撤销：
 * pending-free 的 BO 仍是活对象，持有租约的合法复用必须放行。 */
BOOL A650BoArena::TokenGateLocked(UINT32 token, const VOID *owner, UINT32 *outSlot,
                                  BOOL *outDenied, const VOID **outHolder)
{
    if (outSlot) *outSlot = 0;
    if (outDenied) *outDenied = false;
    if (outHolder) *outHolder = nullptr;
    if (!token || token > kMaxBo) return false;
    Entry &ep = entries_[token - 1];
    if (!ep.handle || ep.token != token) return false;
    if (!OwnedByLocked(ep, owner)) {
        if (outDenied) *outDenied = true;
        if (outHolder) *outHolder = ep.owner_client;
        return false;
    }
    if (ep.unreleasable || ep.leases == 0 || !ep.descriptor) return false;
    ep.free_fence = 0u;   /* v121：合法拿到映射 = 仍在复用这笔活 BO → revive */
    if (outSlot) *outSlot = token - 1;
    return true;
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
        else {
            ready = reinterpret_cast<IOMemoryDescriptor *>(ep->descriptor);
            /* v121：成功取到 descriptor 也算合法复用 → revive（仅 ready 非空时）。 */
            if (ready) ep->free_fence = 0u;
        }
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

    UINT32 slot = 0;

    LockAcquire();
    /* v121：门禁与 host 单测共用 TokenGateLocked；free_fence != 0 不再拒成 Busy，
     * 成功通过（归属 / 租约 / descriptor）即 revive。 */
    if (TokenGateLocked(token, owner, &slot, &denied, &holder)) {
        Entry &ep = entries_[slot];
        md = reinterpret_cast<IOMemoryDescriptor *>(ep.descriptor);
        md->retain();
        wc = ep.write_combined;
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
            ep->free_fence = 0u;   /* v121：客户端元数据写入即 revive */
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
            ep->free_fence = 0u;   /* v121：客户端元数据查询即 revive */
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

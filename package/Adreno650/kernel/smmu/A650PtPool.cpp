/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "A650PtPool.h"
#include "DebugUtil/DebugUtil.h"

#ifdef DAGU_GPU_KERNEL
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <arm/caches_internal.h>
#else
#include <cstdlib>
#endif
#include <string.h>

namespace dagu_gpu {

A650PtPool::A650PtPool()
{
#ifdef DAGU_GPU_KERNEL
    /* 锁在构造时分配：AllocTable 可能在任意线程上下文里被调用（BO 映射来自
     * 客户端线程），不能在那里做“可能失败分配的懒初始化”——失败的锁等于
     * 静默无互斥，两张表会被分到同一个槽位。 */
    lock_ = IOLockAlloc();
    if (!lock_) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "pt pool: IOLockAlloc failed, table allocation is not serialized\n");
    }
#endif
}

A650PtPool::~A650PtPool()
{
    Destroy();
}

#ifdef DAGU_GPU_KERNEL
void *A650PtPool::EnsureLock()
{
    if (void *made = __atomic_load_n(&lock_, __ATOMIC_ACQUIRE)) return made;
    IOLock *fresh = IOLockAlloc();
    if (!fresh) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "pt pool: IOLockAlloc failed on reuse, allocation not serialized\n");
        return nullptr;
    }
    void *expected = nullptr;
    if (__atomic_compare_exchange_n(&lock_, &expected, fresh, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
        return fresh;
    }
    IOLockFree(fresh);
    return expected;
}
#else
void *A650PtPool::EnsureLock() { return nullptr; }
#endif

/* ---- 原始内存（数组扩容用）：内核 IOMalloc / host malloc ------------------ */
void *A650PtPool::RawAlloc(BYTES bytes)
{
#ifdef DAGU_GPU_KERNEL
    return IOMalloc((vm_size_t)bytes);
#else
    return std::malloc(bytes);
#endif
}

void A650PtPool::RawFree(void *p, BYTES bytes)
{
#ifdef DAGU_GPU_KERNEL
    IOFree(p, (vm_size_t)bytes);
#else
    (void)bytes;
    std::free(p);
#endif
}

/* 申请一块 256 KiB chunk 并整块映射成非缓存视图。
 *
 * 为什么必须整块：IOMallocContiguous 分配时会用可缓存 physmap 别名清零，
 * 这些“脏零行”留在 cache 里；随后用 kIOMapInhibitCache 别名写同一物理页，
 * 一旦脏行被驱逐就会把 0 写回内存（真机现象：L2 完好、L3 整页被清成 0，
 * 或 SQE 校验在某个偏移漂移失败）。整块分配后立刻按物理地址 clean+invalidate
 * 把脏行清干净，之后只走非缓存别名，表之间还天然物理连续。 */
Result A650PtPool::AddChunk()
{
    if (chunk_count_ >= max_chunks_) return Result::MemoryFailed;

    if (chunk_count_ == chunk_cap_) {
        UINT32 ncap = chunk_cap_ ? chunk_cap_ * 2u : 4u;
        if (ncap > max_chunks_) ncap = max_chunks_;
        if (ncap <= chunk_count_) return Result::MemoryFailed;
        Chunk *grown = static_cast<Chunk *>(RawAlloc((BYTES)(sizeof(Chunk) * ncap)));
        if (!grown) {
            LOG_ERROR(TAG_GPU, GPU_SMMU, "pt pool: chunk array grow failed (%u -> %u)\n",
                      chunk_cap_, ncap);
            return Result::MemoryFailed;
        }
        if (chunks_) {
            memcpy(grown, chunks_, (BYTES)(sizeof(Chunk) * chunk_count_));
            RawFree(chunks_, (BYTES)(sizeof(Chunk) * chunk_cap_));
        }
        chunks_ = grown;
        chunk_cap_ = ncap;
    }

    Chunk chunk{};
#ifdef DAGU_GPU_KERNEL
    IOPhysicalAddress phys = 0;
    void *raw = IOMallocContiguous((vm_size_t)kChunkBytes, 0x4000, &phys);
    if (!raw) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "pt pool: IOMallocContiguous(%u) failed\n", kChunkBytes);
        return Result::MemoryFailed;
    }
    IODeviceMemory *mem = IODeviceMemory::withRange((IOPhysicalAddress)phys, (IOByteCount)kChunkBytes);
    if (!mem) {
        IOFreeContiguous(raw, (vm_size_t)kChunkBytes);
        return Result::MemoryFailed;
    }
    IOMemoryMap *map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!map) {
        IOFreeContiguous(raw, (vm_size_t)kChunkBytes);
        LOG_ERROR(TAG_GPU, GPU_SMMU, "pt pool: chunk map failed\n");
        return Result::MemoryFailed;
    }
    /* 分配后立刻清掉 physmap 留下的脏零行（见上面的整块理由）。 */
    flush_dcache64((addr64_t)phys, (unsigned)kChunkBytes, 1);
    chunk.own = map;
    chunk.raw = raw;
    chunk.virt = reinterpret_cast<UINT8 *>(map->getVirtualAddress());
    chunk.pa = (UINT64)phys;
#else
    void *raw = nullptr;
    if (posix_memalign(&raw, kTableBytes, kChunkBytes) != 0 || !raw) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "pt pool: posix_memalign(%u) failed\n", kChunkBytes);
        return Result::MemoryFailed;
    }
    memset(raw, 0, kChunkBytes);
    chunk.own = raw;
    chunk.raw = raw;
    chunk.virt = static_cast<UINT8 *>(raw);
    chunk.pa = (UINT64)(UINTPTR)raw;
#endif

    chunks_[chunk_count_++] = chunk;
    LOG_DEBUG(TAG_GPU, GPU_SMMU, "pt pool: chunk #%u pa=0x%llx (%u tables, total %u)\n",
              chunk_count_ - 1u, (unsigned long long)chunk.pa, kTablesPerChunk, chunk_count_);
    return Result::Ok;
}

VOID A650PtPool::ReleaseChunk(UINT32 index)
{
    if (index >= chunk_count_) return;
    Chunk &chunk = chunks_[index];
#ifdef DAGU_GPU_KERNEL
    if (chunk.own) reinterpret_cast<IOMemoryMap *>(chunk.own)->release();
    if (chunk.raw) IOFreeContiguous(chunk.raw, (vm_size_t)kChunkBytes);
#else
    if (chunk.own) std::free(chunk.own);
#endif
    chunk = Chunk{};
    chunk_count_--;
    if (index != chunk_count_) chunks_[index] = chunks_[chunk_count_];
    chunks_[chunk_count_] = Chunk{};
}

Result A650PtPool::AllocTable(PtTable *out)
{
    if (!out) return Result::Argument;
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(EnsureLock());
    if (lock) IOLockLock(lock);
#endif
    const auto unlock = [&]() {
#ifdef DAGU_GPU_KERNEL
        if (lock) IOLockUnlock(lock);
#endif
    };

    /* 先在已有 chunk 里找空闲位：used_mask != ~0 表示还有空表。 */
    for (UINT32 c = 0; c < chunk_count_; c++) {
        if (chunks_[c].used_mask == ~0ull) continue;
        const UINT32 bit = (UINT32)__builtin_ctzll(~chunks_[c].used_mask);
        chunks_[c].used_mask |= (1ull << bit);
        out->virt = reinterpret_cast<UINT64 *>(chunks_[c].virt + (BYTES)(bit * kTableBytes));
        out->pa = chunks_[c].pa + (UINT64)(bit * kTableBytes);
        for (UINT32 i = 0; i < 512u; i++) out->virt[i] = 0;
        used_tables_++;
        if (used_tables_ > peak_tables_) peak_tables_ = used_tables_;
        unlock();
        return Result::Ok;
    }

    if (chunk_count_ >= max_chunks_) {
        LOG_ERROR(TAG_GPU, GPU_SMMU, "pt pool exhausted: %u tables in %u/%u chunks\n",
                  used_tables_, chunk_count_, max_chunks_);
        unlock();
        return Result::MemoryFailed;
    }
    const Result added = AddChunk();
    if (added != Result::Ok) {
        unlock();
        return added;
    }
    const UINT32 c = chunk_count_ - 1u;
    chunks_[c].used_mask |= 1ull;
    out->virt = reinterpret_cast<UINT64 *>(chunks_[c].virt);
    out->pa = chunks_[c].pa;
    for (UINT32 i = 0; i < 512u; i++) out->virt[i] = 0;
    used_tables_++;
    if (used_tables_ > peak_tables_) peak_tables_ = used_tables_;
    unlock();
    return Result::Ok;
}

Result A650PtPool::FreeTable(const PtTable &table)
{
    if (!table.pa) return Result::Argument;
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(EnsureLock());
    if (lock) IOLockLock(lock);
#endif
    Result result = Result::Argument;
    for (UINT32 c = 0; c < chunk_count_; c++) {
        if (table.pa < chunks_[c].pa || table.pa >= chunks_[c].pa + kChunkBytes) continue;
        const UINT64 off = table.pa - chunks_[c].pa;
        if ((off % kTableBytes) != 0) break;
        const UINT32 bit = (UINT32)(off / kTableBytes);
        if ((chunks_[c].used_mask & (1ull << bit)) == 0) break;   /* 重复释放：不重复计数 */
        chunks_[c].used_mask &= ~(1ull << bit);
        if (used_tables_) used_tables_--;
        result = Result::Ok;
        /* 整块空闲就立即回收，但保留 1 块热 chunk：否则“释放最后一张表 →
         * 回收 chunk → 马上又要分配表 → 再申请 chunk”会把映射抖动放大。 */
        if (chunks_[c].used_mask == 0 && chunk_count_ >= 2u) {
            LOG_DEBUG(TAG_GPU, GPU_SMMU, "pt pool: reclaim chunk #%u (pa=0x%llx)\n",
                      c, (unsigned long long)chunks_[c].pa);
            ReleaseChunk(c);
        }
        break;
    }
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    return result;
}

/* v116：还能立刻分配的表数。取池锁读，避免与并发 AllocTable/FreeTable 交错
 * （读一个正在被改的计数只会得到“过期但无害”的估计，而预扩容判据宁可低估）。 */
UINT32 A650PtPool::FreeCount()
{
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(EnsureLock());
    if (lock) IOLockLock(lock);
#endif
    UINT32 free_tables = 0;
    for (UINT32 c = 0; c < chunk_count_; c++) {
        free_tables += (UINT32)__builtin_popcountll(~chunks_[c].used_mask);
    }
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    return free_tables;
}

/* v116：锁外预扩容。调用点在 **A650Smmu::lock_ 之外**（MapWithBits / MapExtentsVm /
 * CreateVm 拿到锁之前），所以这里的 IOMallocContiguous 允许睡眠。
 * 只增加 chunk、不动 used_tables_ —— 因此它对 UsedTables()/PeakTables() 完全透明。 */
Result A650PtPool::EnsureCapacity(UINT32 min_free_tables)
{
    if (!min_free_tables) return Result::Ok;
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(EnsureLock());
    if (lock) IOLockLock(lock);
#endif
    Result result = Result::Ok;
    UINT32 free_tables = 0;
    for (UINT32 c = 0; c < chunk_count_; c++) {
        free_tables += (UINT32)__builtin_popcountll(~chunks_[c].used_mask);
    }
    while (free_tables < min_free_tables) {
        if (chunk_count_ >= max_chunks_) {
            /* 上限打满：不扩容。调用方仍然可以继续（锁内的 AllocTable 会如实报
             * MemoryFailed），这里只留痕，不当成致命错误。 */
            LOG_DEBUG(TAG_GPU, GPU_SMMU,
                      "pt pool: ensure(%u) capped at %u chunks (free=%u)\n",
                      min_free_tables, chunk_count_, free_tables);
            result = Result::MemoryFailed;
            break;
        }
        const Result added = AddChunk();
        if (added != Result::Ok) {
            result = added;
            break;
        }
        free_tables += kTablesPerChunk;
    }
#ifdef DAGU_GPU_KERNEL
    if (lock) IOLockUnlock(lock);
#endif
    return result;
}

VOID A650PtPool::Destroy()
{
#ifdef DAGU_GPU_KERNEL
    IOLock *const lock = static_cast<IOLock *>(lock_);
    if (lock) IOLockLock(lock);
#endif
    for (UINT32 n = chunk_count_; n > 0u; n--) ReleaseChunk(n - 1u);
    if (chunks_) {
        RawFree(chunks_, (BYTES)(sizeof(Chunk) * chunk_cap_));
        chunks_ = nullptr;
    }
    chunk_count_ = 0;
    chunk_cap_ = 0;
    used_tables_ = 0;
    peak_tables_ = 0;
#ifdef DAGU_GPU_KERNEL
    if (lock) {
        IOLockUnlock(lock);
        IOLockFree(lock);
        lock_ = nullptr;
    }
#endif
}

} // namespace dagu_gpu

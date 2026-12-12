/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GAP-22 Phase 1：按需 4 KiB 页表池。
 *
 * 旧实现（A650SmmuPageTable::AllocTable）一次向内核要 4.16 MiB 物理连续内存
 * （1 + 8 + 1056 张表），整块映射成非缓存视图后按槽位切分。问题：
 *   1) 单笔 4.16 MiB 连续物理内存在真机高位内存上会分配失败，而失败发生在
 *      InitContext 之前 —— 没有页表就没有 SMMU，整条 GPU 链路直接死；
 *   2) 池容量是编译期常量，host 单测无法精确测“耗尽路径”；
 *   3) 双 context bank（GAP-22 Phase 1）要让 GPU 与 GMU 各用一张根表，
 *      4.16 MiB 里 1056 张 L3 的容量分配得重新算，风险大。
 *
 * 新实现按需以 **256 KiB chunk（64 张 4 KiB 表）** 为单位申请：
 *   - 一个 chunk 一次 IOMallocContiguous + 一次 IODeviceMemory::withRange +
 *     一次 map(kIOMapAnywhere | kIOMapInhibitCache)，分配后立刻按物理地址
 *     flush_dcache64。逐 4 KiB 映射的写法会把 IOMallocContiguous 留下的
 *     “physmap 脏零行”别名为错误的页（真机现象：L2 完好、L3 整页被清成 0），
 *     整块 chunk 单次映射从根上避开它。
 *   - FreeTable() 把表归还并清位；某 chunk 全部空闲时**立即回收**（但保留 1 块
 *     热 chunk 防抖，避免“释放一张表 → 回收 chunk → 下一张表又申请 chunk”）。
 *   - SetMaxChunks() 只给 host 单测用，用来精确构造耗尽路径。
 *
 * 线程安全：本类自带一把锁（构造时 IOLockAlloc，Destroy 时释放）。锁序固定为
 * “页表锁 → 池锁”，不会反向获取。
 */
#ifndef DAGU_GPU_A650_PT_POOL_H
#define DAGU_GPU_A650_PT_POOL_H
#include "GpuTypes.h"

namespace dagu_gpu {

/* 一张 4 KiB 页表：CPU 视图 + 物理地址（SMMU 走表用的是后者）。 */
struct PtTable {
    UINT64 *virt = nullptr;
    UINT64 pa = 0;
};

class A650PtPool {
public:
    static constexpr UINT32 kTableBytes = 0x1000u;
    static constexpr UINT32 kTablesPerChunk = 64u;                       /* 256 KiB */
    static constexpr UINT32 kChunkBytes = kTablesPerChunk * kTableBytes;
    /* 64 chunk = 4096 张表 = 16 MiB，覆盖插件窗（1024 张）+ 内核/自检区 + 余量。 */
    static constexpr UINT32 kMaxChunks = 64u;

    A650PtPool();
    ~A650PtPool();
    A650PtPool(const A650PtPool &) = delete;
    A650PtPool &operator=(const A650PtPool &) = delete;

    /* 仅供 host 单测：把 chunk 上限压小以精确测耗尽/回收路径。内核构建不需要。 */
    VOID SetMaxChunks(UINT32 chunks) { max_chunks_ = chunks ? chunks : 1u; }

    /* 取一张已清零的 4 KiB 表。池满返回 MemoryFailed。 */
    Result AllocTable(PtTable *out);
    /* 按 PA 反查所属 chunk 与位号并清位；chunk 全空且不是最后一块热 chunk 时回收。 */
    Result FreeTable(const PtTable &table);
    /* 释放全部 chunk（含锁）；可重复调用。 */
    VOID Destroy();

    /* ---- v116：锁外预扩容（Reserve / Commit 两段式）------------------------
     * 背景：AllocTable 在池内没有空位时会**就地 AddChunk()**，而 AddChunk 走的是
     * IOMallocContiguous + IODeviceMemory::map（可能睡眠）。一旦它发生在
     * A650Smmu::lock_ / A650SmmuPageTable::lock_ 的临界区里，就等于在非睡眠锁里
     * 做可能睡眠的分配。v116 起调用方在**拿锁之前**用 EnsureCapacity() 把需要的
     * chunk 预先扩好，锁内的 AllocTable 退化成纯 O(1) 弹栈。
     *
     * FreeCount()：当前还能立刻分配的表数（池锁内读，避免与并发 Alloc/Free 交错）。
     * EnsureCapacity(min_free_tables)：保证至少 min_free_tables 张可立刻分配；
     *   返回 Ok / MemoryFailed（chunk 上限打满或申请失败）。
     * 本函数自己取池锁，**不得**在已持有池锁的调用点里调用。 */
    UINT32 FreeCount();
    Result EnsureCapacity(UINT32 min_free_tables);

    UINT32 UsedTables() const { return used_tables_; }
    UINT32 ChunkCount() const { return chunk_count_; }
    UINT32 PeakTables() const { return peak_tables_; }

private:
    struct Chunk {
        UINT8 *virt = nullptr;    /* 非缓存 CPU 视图 */
        UINT64 pa = 0;
        UINT64 used_mask = 0;     /* bit n = 第 n 张表已分配 */
        void *own = nullptr;      /* 内核：IOMemoryMap*；host：posix_memalign 原始指针 */
        void *raw = nullptr;      /* 内核：IOMallocContiguous 原始指针 */
    };

    Result AddChunk();
    VOID ReleaseChunk(UINT32 index);
    /* Destroy() 会把锁一起释放（“池已完结”）。万一有人 Alloc→Free→Alloc 复用，
     * 这里按需把锁补回来：CAS 发布，并发多余分配的那把直接丢掉。 */
    void *EnsureLock();
    static void *RawAlloc(BYTES bytes);
    static void RawFree(void *p, BYTES bytes);

    Chunk *chunks_ = nullptr;
    UINT32 chunk_count_ = 0;
    UINT32 chunk_cap_ = 0;
    UINT32 max_chunks_ = kMaxChunks;
    UINT32 used_tables_ = 0;
    UINT32 peak_tables_ = 0;
    [[maybe_unused]] void *lock_ = nullptr;   /* 内核：IOLock*；host：无锁（单线程测试） */
};

} // namespace dagu_gpu
#endif

/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* A650BoArena: 用户态 BO 的物理内存 + GPU 地址空间（官方 ABI 语义）。
 *
 * 与旧版的区别（这是官方 ABI 要求的模型，不是可选优化）：
 *  - **Alloc 只分配物理内存**（并建立内核 CPU 视图），**不映射进 GPU 地址空间**；
 *    GPU 地址由客户端在 BoMap 时自己给（`NativeAdrenoDeviceClientIova`）。
 *  - **BoMap** 按客户端给的 iova 做 SMMU 映射，**Unmap** 取消映射并 TLBI。
 *    这正是官方插件第一次调用就依赖的方法（BoMap=3），也是旧版缺的那一环。
 *  - **handle 是 u64**（客户端不透明），内部编码 slot + generation，避免复用成
 *    悬空句柄；`token` 只保留给 CPU 映射（IOConnectMapMemory64 的 type）。
 *  - 每 BO 带 64 B metadata（官方方法 9/10）。
 *
 * 仍是**单 GPU 地址空间**（所有 BO 进同一张 SMMU 页表）；多客户端/每进程页表留到后面。
 */
#ifndef DAGU_GPU_A650_BO_ARENA_H
#define DAGU_GPU_A650_BO_ARENA_H
#include "GpuSmmu.h"
#include "GpuTypes.h"

#ifdef DAGU_GPU_KERNEL
class IOMemoryDescriptor;   /* 全局类型的前向声明：**不要**写成 `struct IOMemoryDescriptor`
                             * —— 在命名空间内写 `struct X` 会新建一个 dagu_gpu::X，
                             * 把全局类遮蔽掉（曾导致 clientMemoryForType 不再匹配基类虚函数）。 */
#endif

namespace dagu_gpu {

class A650BoArena {
public:
    static constexpr UINT32 kMaxBo     = 1024;         /* 多客户端共享的 BO 槽位总数 */
    static constexpr UINT32 kMaxBoShift = 28;          /* 单个 BO 上限 256 MiB */
    static constexpr UINT64 kBoWindowIova = 0x70000000ull;  /* L1[1]，默认/内核自检窗口 */
    static constexpr BYTES  kBoWindowBytes = 0x8000000ull;  /* 128 MiB */
    static constexpr UINT32 kMetadataBytes = 64;
    /* GAP-09：物理段表上限。6 MiB 全按 4 KiB 段拆 = 1536 段；2048 = 8 MiB 全 4 KiB。
     * 超过上限（= 更碎的拆法）就明确失败，不去抢光内核的按页分配。 */
    static constexpr UINT32 kMaxExtents = 2048;

    /* BO 粒度 = 4 KiB 页（本内核 ARM_PGBYTES=4096）。这两个常量是 ABI 校验的单一来源：
     * `A650UserClient::kMethodBoAlloc` 与 `ValidateAlloc` 都引用它们，不各自写 12/24。
     * 官方口径：`NativeAdrenoUserClient.cpp:250` 只要求 `(bytes & 4095) == 0`。 */
    static constexpr UINT32 kMinAlignLog2 = 12;        /* 4 KiB */
    static constexpr UINT32 kMaxAlignLog2 = 24;        /* 16 MiB */
    static constexpr UINT32 kOutputBits   = 36;        /* 物理地址位宽（与 gInfo.params.output_bits 一致） */

    Result Init(GpuSmmu *smmu);
    BOOL Ready() const { return smmu_ != nullptr; }

    /* BO 分配参数的**唯一**校验入口：bytes 非 0 且 4 KiB 整数倍、≤ 单 BO 上限、
     * align_log2 ∈ [kMinAlignLog2, kMaxAlignLog2]。**只校验、不圆整** —— 客户端请求
     * 0x5000 就必须分配 0x5000（R1 的根因是旧实现按 0x4000 粒度圆成 0x8000）。
     * 设备路径（Alloc）与 host 测试（A650BoArenaContract）走同一条判据。 */
    static Result ValidateAlloc(BYTES bytes, UINT32 align_log2);

    /* BoImport 参数校验入口：address/bytes 非 0 且 4 KiB 对齐、无 u64 溢出、bytes ≤ 单 BO 上限。 */
    static Result ValidateImport(UINT64 address, BYTES bytes);

    /* 分配物理内存（不映射）。bytes 必须是 4 KiB 整数倍；align_log2 取 12..24，
     * 同时作为快路径 `IOMallocContiguous` 的物理对齐（不再写死 0x4000）。
     * GAP-09 起物理连续性**不再是硬需求**：先按整块连续分配（contiguous 的两种取值都能
     * 满足）；失败则拆成多个物理段（段内连续、段间不连续）。成功时 GPU 侧仍是一段连续 iova。 */
    Result Alloc(BYTES bytes, UINT32 align_log2, BOOL contiguous, UINT64 *handle,
                 const VOID *owner = nullptr, int pid = 0);

    /* 导入调用方任务的已有页（BoImport / VK_EXT_external_memory_host）：
     * 通过 IOMemoryDescriptor::withAddressRange + prepare 固定页并解析物理段表
     * （相邻 4 KiB 物理页合并成段）。不建内核 CPU 映射，不分配 cpuToken（禁止 BoCpuMap）。
     * 若调用方页只读（prepare 返回 KERN_PROTECTION_FAILURE），自动回退为 kIODirectionOut
     * 并标记 read_only，由 BoMap 剥离写权限。 */
    Result ImportTask(void *task, UINT64 address, UINT64 bytes, const VOID *owner,
                      UINT64 *outHandle, int pid = 0,
                      UINT32 *outStage = nullptr, INT32 *outIoStatus = nullptr);

    /* 内核内部用：分配并映射，iova 从窗口**顶部向下**取，避开客户端自选的地址。
     * 只给自测/内部缓冲用；客户端一律走 Alloc + Map。 */
    Result AllocMapped(BYTES bytes, UINT64 *handle, UINT64 *iova);

    /* ---- 并发（F3 / C2）----
     * 这把锁只保护**元数据**（entries_ / generations_ / live_ / next_kernel_iova_）。
     * 严格两段式纪律：任何 IOFreeContiguous / descriptor->release() /
     * smmu_->Map|Unmap / LOG_* 都必须在**锁外**执行 —— 它们会阻塞或重新进入
     * 本类。做法一律是“持锁把槽位摘出到局部副本，解完锁再释放”。
     * 不在内核构建时 lock_ 为 nullptr，所以 host 单线程测试与之前行为一致。 */
    VOID LockAcquire();
    VOID LockRelease();
    /* CPU 映射 token → handle（clientMemoryForType 反查）。
     * F2：**必须**带 owner。token 就是 slot+1（1..128 可枚举），不带归属校验的话
     * 任何连接都能拿 token=1..128 把别人 BO 的物理页映射进自己地址空间。
     * `owner == nullptr` 只留给内核自检（见类注释的归属规则）。 */
    Result HandleForToken(UINT32 token, UINT64 *handle, const VOID *owner = nullptr);

    /* 把 BO 映射到客户端指定的 GPU 地址（4 KiB 对齐、必须落在调用方窗口内）。
     * writeback / shareability 原样透传给 SMMU 叶子（GAP-10：LeafUnprivFor）。 */
    Result Map(UINT64 handle, UINT64 iova, UINT32 permissions, UINT32 writeback,
               UINT32 shareability, const VOID *owner = nullptr,
               UINT64 window_iova = kBoWindowIova, BYTES window_bytes = kBoWindowBytes);
    /* 取消映射（保留物理内存，可再次 Map 到别处）。 */
    Result Unmap(UINT64 handle, const VOID *owner = nullptr);

    /* GPU 提交完成后，对归属 `owner` 的所有已映射非一致可写导入 BO（如 scanout IOSurface）
     * 执行 CPU D-cache clean+invalidate（dc civac + dsb sy），确保 CPU / 显示读取到
     * GPU 写入 DRAM 的最新像素。host 构建为空操作。 */
    VOID AcquireImportedWritesFor(const VOID *owner);

    Result Free(UINT64 handle, const VOID *owner = nullptr);

    /* ---- 归属与关闭回收（GAP-07 / FL-06；G2：归属粒度 = 连接实例）----
     *
     * 归属**不能按 pid**。fl36 真机实证（gen/bootlog/boot-fl36-20261204-2100/
     * untagged-192517/msgbuf.txt）：同一个进程先建一条**长寿命**设备连接
     * （`open#5`，type=0x4147，持有 BoMap/BoCpuMap/Submit 所需的全部 BO），
     * 随后又反复**开关短寿命探针连接**（`open#6/#7/#8`，type=0x41476814 /
     * 0x41476802 / 0x41476803，`calls=0`，活约 100 ms）。按 pid 回收时，
     * `open#6` 的 clientClose 把 `open#5` 的 BO 全部退回 arena：
     *   :2094  CLOSE pid=58 type=0x41476814 this-pid-open#6 calls=0
     *   :2107  ReleaseAllFor() clientClose pid=58 released 1 BO(s), deferred 4
     *   :2122  BoCpuMap depth=1 pid=58 -> 0xe00002c2 BadArgument
     *   :2174  EXIT how=clientDied pid=58 comm=backboardd xstat=0x6   ← SIGABRT
     * pid=155 同型（:2648 / :2660 / :2699 `map refused (unknown handle)` / :2707 crashed）。
     * ⇒ 归属与回收一律按**连接实例**（`AGXDeviceUserClient *this`），pid 只进日志。
     * 多客户端/每进程 arena 仍是后续 GAP-22。 */
    VOID SetOwner(UINT64 handle, const void *client, int pid = 0);
    /* 释放**该连接实例**持有的全部 BO（先 Unmap 再 Free）。返回释放个数。
     * `client == nullptr` 直接返回 0：`owner_client == nullptr` 表示内核内部缓冲
     * （`AllocMapped` 自己的 icache / ring 等），不随任何用户连接关闭回收。 */
    UINT32 ReleaseAllFor(const void *client, int pid = 0);
    /* 回收孤立 BO（用户映射已消失的）。Alloc 内部会先调它。 */
    UINT32 ReapOrphans();
    Result Lookup(UINT64 handle, UINT64 *iova, BYTES *bytes, const VOID *owner = nullptr);
    /* 查询 BO 是否为 BoImport 导入 / 是否只读（未找到或归属不匹配返回 false）。 */
    BOOL IsImported(UINT64 handle, const VOID *owner = nullptr);
    BOOL IsReadOnly(UINT64 handle, const VOID *owner = nullptr);
    /* 该 BO 的 CPU 视图（非缓存映射的内核 VA）。 */
    Result Mapping(UINT64 handle, void **cpu, BYTES *bytes, const VOID *owner = nullptr);
    /* CPU 映射用的 token（BO 的 slot 编号 + 1），只给 IOConnectMapMemory64 用。 */
    Result CpuToken(UINT64 handle, UINT32 *token, const VOID *owner = nullptr);
#ifdef DAGU_GPU_KERNEL
    /* 该 BO 的 IOMemoryDescriptor（给 IOConnectMapMemory64/clientMemoryForType 用）。
     * **必须缓存复用**：IOConnectUnmapMemory64 会再次调用 clientMemoryForType，
     * 只有同一份描述符的映射才被它 unmap；每次新建描述符会让 unmap 变成静默 no-op，
     * 用户 PTE 越过 BoFree 存活，最终在释放页时触发 pmap 断言。 */
    Result Descriptor(UINT64 handle, IOMemoryDescriptor **md, const VOID *owner = nullptr);
#endif

    Result SetMetadata(UINT64 handle, const char *text, UINT32 bytes, const VOID *owner = nullptr);
    Result GetMetadata(UINT64 handle, char *text, UINT32 capacity, UINT32 *out_bytes,
                       const VOID *owner = nullptr);

    UINT32 Live() const { return live_; }
    static constexpr UINT64 WindowStart() { return kBoWindowIova; }
    static constexpr UINT64 WindowBytes() { return kBoWindowBytes; }

#ifndef DAGU_GPU_KERNEL
    /* ---- host 单测专用入口（设备构建不编译）----
     * host 上没有 IOKit，Alloc/ImportTask 都不存在，entries_ 永远是空的，于是
     * Map/Unmap/Free 的 busy 占位与重叠判定在 host 上“无条目可跑”。这个入口只登记
     * 一条**纯元数据** BO（pa/raw/extents 全 0，不分配任何物理内存），让并发 Map
     * 的真时序能被真实驱动（见 tests/gpu_host_tests.cpp 的 A650BoArenaConcurrentMap）。
     * 产品代码不得调用；名字里带 HostTest 就是为了让误用一眼可见。 */
    Result SeedHostTestEntry(BYTES bytes, const VOID *owner, UINT64 *handle);
#endif

private:
    /* ---- GAP-09：BO 不再要求物理连续 ----
     * 快路径仍是一次 `IOMallocContiguous(bytes, 1 << align_log2)` 的**一整块**连续物理
     * （物理对齐按客户端要求推导，不存在写死的 0x4000）；
     * 只有它失败时才走慢路径，把同样字节数拆成多个物理段：
     *   - 段**内**物理连续（由 IOMallocContiguous 保证），段**间**不连续；
     *   - 因此 SMMU 映射只能逐段做（A650Smmu::MapUnpriv 内部按页写 PTE，段内一次调用即可）；
     *   - `raw` 是 IOMallocContiguous 返回的 CPU VA，IOFreeContiguous 必须用原值。 */
    struct Extent {
        void  *raw;      /* 该段的 CPU VA（IOFreeContiguous 的第一个参数） */
        UINT64 pa;       /* 该段起始物理地址（4 KiB 对齐） */
        UINT32 bytes;    /* 该段字节数（4 KiB 倍数） */
        UINT32 reserved;
    };

    struct Entry {
        UINT64 handle = 0;      /* 0 = 空槽 */
        UINT32 token = 0;       /* CPU 映射 token（slot + 1） */
        UINT64 iova = 0;        /* 0 = 未映射 */
        UINT64 pa = 0;
        BYTES  bytes = 0;
        void  *raw = nullptr;
        /* GAP-09：extents == nullptr → 快路径（raw/pa 描述一整块连续物理）；
         * extents != nullptr → 慢路径，物理内存由段表描述（每段内部连续）。
         * extent_bytes 是段表本身的分配字节数 —— IOFree 必须收到与 IOMalloc 相同的值。 */
        UINT32 extent_count = 0;
        UINT32 extent_bytes = 0;
        Extent *extents = nullptr;
        void  *map = nullptr;
        const void *owner_client = nullptr;
        /* 归属连接实例（`AGXDeviceUserClient *this`）。`nullptr` = 内核内部缓冲，
         * 不随任何用户连接关闭回收。回收按它比较，**不按 pid**（G2 / fl36 实证）。 */
        int    owner_pid = 0;   /* 分配者 pid：**仅日志诊断**，不参与归属判定 */
        /* 孤立 BO：clientClose 时发现用户 PTE 还活着（descriptor retain>1），
         * 不能立刻释放物理页——否则进程里残留的 PTE 指向已回收的页（UAF）。
         * 标记后由下一次 Alloc 在安全时回收槽位。见 F1（_work/reports/devcreate-audit.md）。 */
        bool   orphaned = false;
        /* BoImport 标记：imported 表示页归调用方任务所有（非本驱动分配），
         * read_only 表示仅能以只读方式固定，prepared 表示已调用 descriptor->prepare()。 */
        bool   imported = false;
        bool   read_only = false;
        bool   prepared = false;
        /* 非一致可写导入 BO（imported && !read_only && (eff_perms & 2u) && eff_wb == 0）：
         * Map / Submit 完成 / Unmap / Free 时通过 phystokv + dc civac 维护 CPU D-cache。 */
        bool   needs_cache_maint = false;
        /* ---- F3：两段式 Map 的占位标记 ----
         * Map 现在是“锁内校验 + 置位 → 锁外调 SMMU → 锁内回写结果”。`busy` 就是
         * 这个中间态的占用标记：它挡住另一个线程同时 map 同一笔 BO。
         * `pending_iova` 是这个中间态里**真正的目标区间起点**：锁内通过全部校验、
         * 置 busy 的同一处写入，回写 iova（成功）或撤销 busy（失败）的同一处清 0。
         * 重叠检查**必须**读它：拿“当前请求的 iova”去顶替兄弟 BO 的起点，会让
         * `iova < iova + other_bytes && iova < req_end` 数学恒真 —— 任何并发 Map
         * （哪怕地址毫不相干）都被拒成 BadArgument，真机后果是 backboardd /
         * SpringBoard 在 13–64 ms 内 SIGSEGV (xstat=0xb)。
         * `busy` 有两个置位点，都**在同一处**写 `pending_iova`、在各自收尾时清 0：
         *   ① Map 在锁内置位（pending_iova = 本次目标 iova），锁外 SMMU 映射后回写；
         *   ② Unmap 在锁内把 iova 摘走的同时置位（pending_iova = 被拆的那段，因为它
         *      已经不在 `iova` 字段上了），锁外 SMMU 拆除后清 0。
         * Free 只**检查** busy（见 busy 直接返回 Busy），自己不解占；回收时整条 Entry
         * 清零，两个字段自然归零。因此“busy 但 pending_iova == 0”今天不可能出现，
         * Map 里的取值式仍保留了按 `iova` 回退的防御分支。 */
        bool   busy = false;
        UINT64 pending_iova = 0;   /* busy 期间占用的区间起点（Map 目标 / Unmap 拆的那段）；0 = 无在途操作 */
        /* 客户端请求的叶子属性（GAP-10）：只要诊断用，映射失败时能直接看出
         * 是哪一组属性建的叶子。iova 提交后不再变化。 */
        UINT32 writeback = 0;
        UINT32 shareability = 0;
        UINT32 metadata_bytes = 0;
        char   metadata[kMetadataBytes]{};
#ifdef DAGU_GPU_KERNEL
        void  *descriptor = nullptr;   /* IOMemoryDescriptor*，首次 BoCpuMap 时创建并缓存 */
#endif
    };
    /* 在锁内按 handle 找条目（调用者已持锁）。返回 nullptr = 没有这样的句柄。
     * 整 64 位（含 generation）逐项比较：既挡住越界 slot，也挡住槽位复用后
     * 残留的悬空 / 伪造句柄（HandleSlot() 对任意 u64 都可能给出 0xFFFFFFFF）。 */
    Entry *SlotLocked(UINT64 handle);
    /* 导入 / 拒绝归属：`owner == nullptr` 只用于内核自检。与条目比 3 种情况：
     *   条目无主（内核内部缓冲，AllocMapped 建的） → 任何 owner 都不许碰；
     *   条目有主但不等                             → 拒绝并记 LOG_ERROR(TAG_GPU, GPU_BO)（F2）；
     *   相等或 owner==nullptr                      → 放行。 */
    static BOOL OwnedByLocked(const Entry &e, const void *owner);

    /* CPU D-cache 物理页维护（dc civac via phystokv + dsb sy）；host 构建为空操作。 */
    static VOID MaintainSpans(const Extent *segs, UINT32 seg_count, UINT64 pa, BYTES bytes);
    static VOID MaintainEntryCache(const Entry &e);

#ifdef DAGU_GPU_KERNEL
    /* ---- GAP-09 慢路径（只有内核构建才有 IOKit 分配器）---- */
    /* 用"尽量大的块"贪心拼出 bytes（2 MiB→256 KiB→64 KiB→4 KiB，任一块失败就永久
     * 降级）。成功时填好 e 的 extents/extent_count/extent_bytes/pa/descriptor/map；
     * 失败时把中间分配全部释放，且不改动 e。 */
    static Result AllocFragmented(BYTES bytes, Entry *e, UINT64 handle);
    /* 段表 → IOMemoryDescriptor：单段沿用 withPhysicalAddress，多段用 withAddressRanges。 */
    static Result BuildDescriptor(Entry *e);
    /* 释放段表里的所有物理段 + 段表本身，并把三个 extent 字段清零。 */
    static VOID   FreeExtents(Entry *e);
    /* 多段 SMMU 映射：逐段一次 MapUnpriv；失败时回滚已建的部分。 */
    /* 段表**副本**（调用方在锁内拷好、锁外传入）：arena 元数据不出临界区，
     * 避免“SMMU 锁内读 arena”与 Free 的 arena→SMMU 顺序形成反向锁。 */
    Result MapExtents(const Extent *segs, UINT32 count, UINT64 iova,
                      UINT32 writeback, UINT32 shareability);
#endif
    GpuSmmu *smmu_ = nullptr;
    /* F3/C2：元数据锁（`#ifdef DAGU_GPU_KERNEL`，IOLockAlloc/Free，Init 里建）。
     * 用不透明指针而不是 IOLock*：host 构建没有 IOKit，头文件也不该拖进 IOLock。 */
    [[maybe_unused]] void *lock_ = nullptr;
    Entry entries_[kMaxBo]{};
    UINT32 generations_[kMaxBo]{};
    UINT64 next_kernel_iova_ = kBoWindowIova + kBoWindowBytes;   /* 向下分配 */
    UINT32 live_ = 0;
};

} // namespace dagu_gpu
#endif

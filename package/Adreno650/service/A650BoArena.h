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
 *
 * ---- v110：pmap_assert_free 根治 ----
 * v109 真机 291 s panic：`pmap_assert_free: Found at least one mapping to 0xf1c14000
 * (User CPU mapping)`。根因是旧实现用 `IOMallocContiguous()` 拿内核页，再用**不绑
 * vm_object** 的 `IOMemoryDescriptor::withPhysicalAddress()/withAddressRanges(task=null)`
 * 交给 `clientMemoryForType` 映进用户态：用户 PTE 指着裸物理页，物理页却归内核
 * kalloc 所有。进程被 Jetsam SIGKILL 生成 Corpse 时 `IOMemoryMap::taskDied()` 跳过
 * unmap（retain 归 1 但 Corpse pmap 仍留 PTE），`IOFreeContiguous()` 直接触发断言。
 *
 * 现在的模型（对齐上游 Adreno740 NativeAdrenoMemory.cpp:220-253 / :476-500）：
 *  - 用户 BO 一律是 **`IOBufferMemoryDescriptor` 自己持有内存**（`Backing::System`），
 *    用户映射映的是**它的 vm_object**，页不能被回收于映射之下；释放只走
 *    `complete()` + `release()`，没有 `IOFreeContiguous`。
 *  - 需要内核 CPU 视图的内部缓冲（`AllocMapped`）走 `Backing::Contig`
 *    （`inTaskWithPhysicalMask(kernel_task, …)`，内核 VA 取 `getBytesNoCopy()`）。
 *  - 用户映射的生命期用**租约计数**（`leases`）显式管理，不再靠
 *    `md->getRetainCount() > 1` 猜测。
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
    /* 槽位总数。上限受**两道**约束：
     *  ① 绝对上限 0xC0DE 以下 —— `clientMemoryForType` 把 token 当 type 用，而 0xC0DE
     *     是隧道 mailbox 的 type；token = slot + 1 绝不允许撞上它；
     *  ② 槽位必须能由 handle 的低 32 位 O(1) 反查（见 SlotLocked）。
     * 1024 → 2048：多客户端（backboardd/SpringBoard/Poster/Wallpaper）同时持几百笔 BO
     * 时 1024 会耗尽，Alloc 只能失败。 */
    static constexpr UINT32 kMaxBo     = 2048;
    static constexpr UINT32 kMaxBoShift = 28;          /* 单个 BO 上限 256 MiB */
    static constexpr UINT64 kBoWindowIova = 0x70000000ull;  /* L1[1]，默认/内核自检窗口 */
    static constexpr BYTES  kBoWindowBytes = 0x8000000ull;  /* 128 MiB */
    static constexpr UINT32 kMetadataBytes = 64;
    /* v111：物理段表上限 = **单个 BO 的最坏打散程度** = 单 BO 上限页数
     * （kMaxBoShift = 28 → 256 MiB / 4 KiB = 65536 页）。
     *
     * 旧值 2048 只够 8 MiB 全按 4 KiB 打散，真机实证（v110）100% 复现：
     *   `[E GPU::bo] WalkPages() bo spans: 4000 pages fragment into more than
     *    kMaxExtents=2048 runs` —— backboardd 导入 0xfa0000（16 MiB = 4000 页）
     *    全屏帧缓冲失败 → 灰屏；`0xa00000`（10 MiB = 2560 页）BoAlloc 同样失败。
     * 上限必须 ≥ 单 BO 上限页数，否则合法 BO 会被段表判据拒成 MemoryFailed。
     *
     * 抬高上限**不增加**常规 BO 的核堆占用：WalkPages 按合并后的**实际**段数 runs
     * 精确分配段表（连续 BO 连临时 Extent[] 都不分配），不按本上限固定预留。 */
    static constexpr UINT32 kMaxExtents = 1u << (kMaxBoShift - 12);   /* = 65536 */

    /* BO 粒度 = 4 KiB 页（本内核 ARM_PGBYTES=4096）。这两个常量是 ABI 校验的单一来源：
     * `A650UserClient::kMethodBoAlloc` 与 `ValidateAlloc` 都引用它们，不各自写 12/24。
     * 官方口径：`NativeAdrenoUserClient.cpp:250` 只要求 `(bytes & 4095) == 0`。 */
    static constexpr UINT32 kMinAlignLog2 = 12;        /* 4 KiB */
    static constexpr UINT32 kMaxAlignLog2 = 24;        /* 16 MiB */
    static constexpr UINT32 kOutputBits   = 36;        /* 物理地址位宽（与 gInfo.params.output_bits 一致） */

    /* 一个物理段：**段内**物理连续，段与段之间不保证。 */
    struct Extent {
        UINT64 pa;       /* 该段起始物理地址（4 KiB 对齐） */
        UINT32 bytes;    /* 该段字节数（4 KiB 倍数） */
        UINT32 reserved;
    };

    /* `outputBits` 是物理地址位宽：段校验的 paLimit = 1 << outputBits，默认 36（与
     * gInfo.params.output_bits 一致）。保留默认参数，既有 `Init(smmu)` 调用点不用改。 */
    Result Init(GpuSmmu *smmu, UINT32 outputBits = kOutputBits);
    BOOL Ready() const { return smmu_ != nullptr; }

    /* BO 分配参数的**唯一**校验入口：bytes 非 0 且 4 KiB 整数倍、≤ 单 BO 上限、
     * align_log2 ∈ [kMinAlignLog2, kMaxAlignLog2]。**只校验、不圆整** —— 客户端请求
     * 0x5000 就必须分配 0x5000（R1 的根因是旧实现按 0x4000 粒度圆成 0x8000）。
     * 设备路径（Alloc）与 host 测试（A650BoArenaContract）走同一条判据。 */
    static Result ValidateAlloc(BYTES bytes, UINT32 align_log2);

    /* BoImport 参数校验入口：address/bytes 非 0 且 4 KiB 对齐、无 u64 溢出、bytes ≤ 单 BO 上限。 */
    static Result ValidateImport(UINT64 address, BYTES bytes);

    /* 分配物理内存（不映射进 GPU）。bytes 必须是 4 KiB 整数倍；align_log2 取 12..24。
     *
     * 背衬类型由调用方语义决定，**不再**是"先试连续、失败拆段"：
     *  - 用户态 BO → `Backing::System`：`IOBufferMemoryDescriptor::inTaskWithOptions(
     *      nullptr, InOut|MapperNone|Pageable|(wc?WriteCombine:0), bytes, 4K)`。
     *    页由 VM 按需 fault-in（自动零填充），所以既没有 `<4 GiB` 低端内存限制，
     *    也没有 163 ms 的连续扫盘；用户映射映的是它自己的 vm_object。
     *  - `write_combined`：客户端没宣告 OwnedCoherent 时（`kParamsOwnedCoherent` 为 0）
     *    为 TRUE —— Turnip 自己也会用 `kIOMapWriteCombineCache` 映射这类 BO。
     */
    Result Alloc(BYTES bytes, UINT32 align_log2, BOOL contiguous, UINT64 *handle,
                 const VOID *owner = nullptr, int pid = 0, BOOL write_combined = false);

    /* 导入调用方任务的已有页（BoImport / VK_EXT_external_memory_host）：
     * 通过 IOMemoryDescriptor::withAddressRange + prepare 固定页并解析物理段表
     * （相邻 4 KiB 物理页合并成段）。不建内核 CPU 映射，不分配 cpuToken（禁止 BoCpuMap）。
     * 若调用方页只读（prepare 返回 KERN_PROTECTION_FAILURE），自动回退为 kIODirectionOut
     * 并标记 read_only，由 BoMap 剥离写权限。 */
    Result ImportTask(void *task, UINT64 address, UINT64 bytes, const VOID *owner,
                      UINT64 *outHandle, int pid = 0,
                      UINT32 *outStage = nullptr, INT32 *outIoStatus = nullptr);

    /* 内核内部用：分配（`Backing::Contig`，内核 VA 可直接读写）并映射，iova 从窗口
     * **顶部向下**取，避开客户端自选的地址。只给自测/内部缓冲用；客户端一律走
     * Alloc + Map。 */
    Result AllocMapped(BYTES bytes, UINT64 *handle, UINT64 *iova);

    /* ---- 并发（F3 / C2）----
     * 这把锁只保护**元数据**（entries_ / generations_ / live_ / next_kernel_iova_）。
     * 严格两段式纪律：任何 descriptor->complete()/release()、smmu_->Map|Unmap、LOG_*
     * 都必须在**锁外**执行 —— 它们会阻塞或重新进入本类。做法一律是"持锁把槽位摘出
     * 到局部副本，解完锁再释放"。不在内核构建时 lock_ 为 nullptr，所以 host 单线程
     * 测试与之前行为一致。 */
    VOID LockAcquire();
    VOID LockRelease();
    /* CPU 映射 token → handle（诊断/历史入口）。token 就是 slot+1，**必须**带 owner：
     * 不带归属校验的话任何连接都能拿 token=1..2048 枚举别人的 BO。
     * `owner == nullptr` 只留给内核自检（见类注释的归属规则）。 */
    Result HandleForToken(UINT32 token, UINT64 *handle, const VOID *owner = nullptr);

    /* ---- CPU 映射租约（v110；替代 md->getRetainCount() 猜测）----
     * BoCpuMap 取一份租约（`leases++`，返回 token = slot + 1），BoCpuUnmap 还一份。
     * 与上游 NativeAdrenoUserClient.cpp:802-827 的 `mapping_leases` 一一对应。
     * 线程安全（持 LockAcquire()），全部带归属校验：
     *  - 导入 BO（页归调用方）、`unreleasable` BO、没有 descriptor 的条目一律拒绝；
     *  - 计数到 0xFFFFFFFF 返回 MemoryFailed（上游返回 kIOReturnNoResources）。 */
    Result Lease(UINT64 handle, UINT32 *outToken, const VOID *owner);
    /* 归还租约：token 必须等于 slot + 1，且 `leases > 0`。 */
    Result Unlease(UINT64 handle, UINT32 token, const VOID *owner);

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

    /* 释放一笔 BO。
     *  - `leases > 0`（客户端走了 never_unmap 直接 BoFree）⇒ **先把 iova 交还**（锁内摘
     *    iova、锁外 smmu_->Unmap，保留 fl27 的防 VA 重叠机制），内存留到映射消失，
     *    返回 Busy。`owner == nullptr`（内核回收路径）时同时标记 orphaned。
     *  - 否则摘槽 → 锁外：Unmap → `complete()`（失败则**隔离泄漏、绝不 release**，
     *    对齐上游 NativeAdrenoMemory.cpp:492-495）→ `release()` → 释放段表。
     * 不再有 `getRetainCount() > 1` 作为释放门禁。 */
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
     * 进循环前先把该 owner 名下所有条目的 `leases` 清零 —— 前提是调用方
     * （clientClose/clientDied/free）**已先调用 `dropViews()`** 拆掉 IOMemoryMap。
     * `client == nullptr` 直接返回 0：`owner_client == nullptr` 表示内核内部缓冲
     * （`AllocMapped` 自己的 icache / ring 等），不随任何用户连接关闭回收。 */
    UINT32 ReleaseAllFor(const void *client, int pid = 0);
    /* 回收孤立 BO（用户映射已消失的）。Alloc 内部会先调它。 */
    UINT32 ReapOrphans();
    Result Lookup(UINT64 handle, UINT64 *iova, BYTES *bytes, const VOID *owner = nullptr);
    /* 查询 BO 是否为 BoImport 导入 / 是否只读（未找到或归属不匹配返回 false）。 */
    BOOL IsImported(UINT64 handle, const VOID *owner = nullptr);
    BOOL IsReadOnly(UINT64 handle, const VOID *owner = nullptr);
    /* 该 BO 的内核 CPU 视图（只有 `Backing::Contig` 才有；归还的是 `getBytesNoCopy()`）。 */
    Result Mapping(UINT64 handle, void **cpu, BYTES *bytes, const VOID *owner = nullptr);
    /* CPU 映射用的 token（BO 的 slot 编号 + 1），只给 IOConnectMapMemory64 用。 */
    Result CpuToken(UINT64 handle, UINT32 *token, const VOID *owner = nullptr);
#ifdef DAGU_GPU_KERNEL
    /* 该 BO 的 IOMemoryDescriptor（诊断/兼容入口；clientMemoryForType 走
     * `DescriptorForToken`）。**不再现场构建**：v110 起 descriptor 就是分配时那个
     * owning `IOBufferMemoryDescriptor`，缓存在 Entry 里直到 Free。 */
    Result Descriptor(UINT64 handle, IOMemoryDescriptor **md, const VOID *owner = nullptr);

    /* `clientMemoryForType` 专用：token → descriptor（**锁内 `retain()`**，调用方
     * 用完必须 `release()`，引用计数平衡）。校验 `leases > 0 && !unreleasable &&
     * OwnedByLocked` —— 只有真的持有 CPU 映射租约的租户才能拿到描述符，杜绝
     * "枚举 token = 1..2048 把别人 BO 的物理页映进自己地址空间"。 */
    Result DescriptorForToken(UINT32 token, IOMemoryDescriptor **outMd,
                              BOOL *outWriteCombined, const VOID *owner);

    /* `AGXDeviceUserClient::dropViews()` 用：把本连接名下**还持有 descriptor** 的
     * BO 的描述符快照出来（每个都 `retain()`，调用方用完 `release()`），供调用方
     * **锁外**逐个 `removeMappingForDescriptor()`。`*cursor` 是 entries_ 下标游标，
     * 首次传 0，返回 0 表示取完。 */
    UINT32 SnapshotMappedDescriptors(const VOID *owner, IOMemoryDescriptor **outMds,
                                     UINT32 cap, UINT32 *cursor);
#endif

    /* 段表构建（纯逻辑、host 可编译可测）：把逐页物理地址 `pas[0..pages)` 里**相邻**
     * 的页合并成段，写进 `out`（容量 `cap`）。返回：
     *   Argument    —— 入参非法 / 某页 pa 为 0、非 4 KiB 对齐、或 `pa + 4 KiB > paLimit`；
     *   MemoryFailed —— 合并后的段数超过 `cap`（= 比 kMaxExtents 更碎）；
     *   Ok          —— `*outCount` 为段数（pages 非 0 时 ≥ 1）。
     * `out == nullptr` 是**只校验 + 计数**模式（v111）：完整的 pa 合法性校验照做、
     * `cap` 上限照判，只是不写段表 —— `*outCount` 仍是合并后的**实际**段数。
     * WalkPages 用它先算 runs 再按 runs 精确分配段表，校验逻辑只有这一份，不复制。
     * 单独抽出来是为了让 host 单测能直接钉住"合并 + 上限 + 越界"三条判据。 */
    static Result BuildSpans(const UINT64 *pas, UINT32 pages, UINT64 paLimit,
                             Extent *out, UINT32 cap, UINT32 *outCount);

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
     * 一条**纯元数据** BO（pa/extents 全 0，不分配任何物理内存），让并发 Map 的真时序
     * 能被真实驱动（见 tests/gpu_host_tests.cpp 的 A650BoArenaConcurrentMap）。
     * handle 用合法的 `MakeHandle(slot, gen)`（低 32 位 == slot + 1），保证 O(1)
     * SlotLocked 与单测一致。产品代码不得调用。 */
    /* `descriptor`/`leases` 两个可选参数只服务 Lease/Unlease/Free 的契约用例：
     * host 上 `Lease` 要求 `descriptor != nullptr`（真机那是 owning 的
     * IOBufferMemoryDescriptor），而"租约计数到 0xFFFFFFFF 返回 MemoryFailed"这条
     * 溢出保护没法靠 loop 4G 次去构造。两者都是**纯元数据**（descriptor 只是
     * `!= nullptr` 的判据，host 上永不解引用、也永不 release）：host 构建的 Free 没有
     * 任何 IOKit 释放路径（`#ifdef DAGU_GPU_KERNEL` 之外只 Unmap + 清槽），设备构建
     * 根本不编译这个入口。 */
    Result SeedHostTestEntry(BYTES bytes, const VOID *owner, UINT64 *handle,
                             VOID *descriptor = nullptr, UINT32 leases = 0);
#endif

private:
    /* 物理内存的**背衬**（谁持有这些页）：决定释放路径，也决定 Free 会不会有
     * `IOFreeContiguous`（v110 起：永不）。 */
    struct Entry {
        enum class Backing : UINT8 { None = 0, System = 1, Contig = 2, Imported = 3 };

        UINT64 handle = 0;      /* 0 = 空槽 */
        UINT32 token = 0;       /* CPU 映射 token（slot + 1） */
        UINT64 iova = 0;        /* 0 = 未映射 */
        UINT64 pa = 0;
        BYTES  bytes = 0;
        Backing backing = Backing::None;
        /* 用户 CPU 映射租约数（BoCpuMap / BoCpuUnmap 维护）。>0 时物理页**不能**回收：
         * 用户 PTE 指着这个描述符的页（Corpse 的 taskDied 可能不拆 PTE）。 */
        UINT32 leases = 0;
        /* v110：内存由 descriptor 自己持有，extents 只描述物理布局（用于 SMMU 映射与
         * cache 维护），**不再**用于 IOFreeContiguous。extents == nullptr 表示单段，
         * 用 `pa`/`bytes` 描述。extent_bytes 是段表本身的分配字节数。 */
        UINT32 extent_count = 0;
        UINT32 extent_bytes = 0;
        Extent *extents = nullptr;
        const void *owner_client = nullptr;
        /* 归属连接实例（`AGXDeviceUserClient *this`）。`nullptr` = 内核内部缓冲，
         * 不随任何用户连接关闭回收。回收按它比较，**不按 pid**（G2 / fl36 实证）。 */
        int    owner_pid = 0;   /* 分配者 pid：**仅日志诊断**，不参与归属判定 */
        /* 孤立 BO：用户映射租约已清零但映射仍存活（Jetsam Corpse 的 taskDied 不拆
         * PTE 就是这种形态），不能立刻释放页。标记后由下一次 Alloc 在安全时回收。 */
        bool   orphaned = false;
        /* BoImport 标记：imported 表示页归调用方任务所有（非本驱动分配），
         * read_only 表示仅能以只读方式固定，prepared 表示已调用 descriptor->prepare()。 */
        bool   imported = false;
        bool   read_only = false;
        bool   prepared = false;
        /* 非一致可写导入 BO（imported && !read_only && (eff_perms & 2u) && eff_wb == 0）：
         * Map / Submit 完成 / Unmap / Free 时通过 phystokv + dc civac 维护 CPU D-cache。 */
        bool   needs_cache_maint = false;
        /* 分配时按客户端宣告的 OwnedCoherent **反向**选定的缓存属性（非一致 ⇒ write
         * combined）。`clientMemoryForType` 用它校正用户映射的 cache mode。 */
        bool   write_combined = false;
        /* 永不回收（上游 `unreleasable` 的同名语义：BO 已交出 descriptor 但页归别人，
         * 例如正在被显示控制器扫描的扫描输出）。当前没有任何路径置位，保留给后续
         * scanout 锁；Free/Lease/DescriptorForToken 一致地把它们拒成 Busy。 */
        bool   unreleasable = false;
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
         * 清零，两个字段自然归零。 */
        bool   busy = false;
        UINT64 pending_iova = 0;   /* busy 期间占用的区间起点（Map 目标 / Unmap 拆的那段）；0 = 无在途操作 */
        /* 客户端请求的叶子属性（GAP-10）：只要诊断用，映射失败时能直接看出
         * 是哪一组属性建的叶子。iova 提交后不再变化。 */
        UINT32 writeback = 0;
        UINT32 shareability = 0;
        UINT32 metadata_bytes = 0;
        char   metadata[kMetadataBytes]{};
        /* owning IOMemoryDescriptor*（分配时建立、缓存在这里直到 Free）。void* 而不是
         * 具名指针：host 构建没有 IOKit，而 Entry 的布局在两种构建里各自一致即可。
         * v110 起用户映射直接拿这个本体 descriptor（不再是按需新建的物理地址描述符）。 */
        void  *descriptor = nullptr;
    };
    /* 在锁内按 handle 找条目（调用者已持锁）。**O(1)**：handle 低 32 位 = slot + 1
     * （`MakeHandle` 的编码），所以 low ∈ (0, kMaxBo] 直接定位 `entries_[low - 1]`，
     * 再用整 64 位比较确认 generation —— 既挡住了槽位复用后残留的悬空/伪造句柄，
     * 也把旧实现的线性扫描（2048 槽 × 每次 Map/Free/Lookup）变成一次寻址。 */
    Entry *SlotLocked(UINT64 handle);
    /* 锁内把 `src`（锁外建好的背衬）装进一个空槽并生成 handle（纯元数据）。
     * 槽满返回 MemoryFailed，由调用方在锁外释放 `src` 的 descriptor/段表。 */
    Result InsertEntry(Entry *src, const VOID *owner, int pid, UINT64 *outHandle);
    /* 导入 / 拒绝归属：`owner == nullptr` 只用于内核自检。与条目比 3 种情况：
     *   条目无主（内核内部缓冲，AllocMapped 建的） → 任何 owner 都不许碰；
     *   条目有主但不等                             → 拒绝并记 LOG_ERROR(TAG_GPU, GPU_BO)（F2）；
     *   相等或 owner==nullptr                      → 放行。 */
    static BOOL OwnedByLocked(const Entry &e, const void *owner);

    /* CPU D-cache 物理页维护（dc civac via phystokv + dsb sy）；host 构建为空操作。 */
    static VOID MaintainSpans(const Extent *segs, UINT32 seg_count, UINT64 pa, BYTES bytes);
    static VOID MaintainEntryCache(const Entry &e);

#ifdef DAGU_GPU_KERNEL
    /* ---- v110：背衬构建（只有内核构建才有 IOKit 分配器）---- */
    /* 建 bmd（System/Contig）→ prepare() → 逐 4 KiB `getPhysicalSegment` 校验 →
     * BuildSpans 合并 → 缓存维护。成功时填好 e 的 descriptor/prepared/backing/
     * pa/extents/bytes；失败时把中间资源全部释放，且不改动 e 的可见状态。 */
    static Result BuildOwned(BYTES bytes, UINT32 align_log2, BOOL write_combined,
                             Entry::Backing backing, UINT64 pa_limit, Entry *e);
    /* 逐页取物理地址 → BuildSpans 计数（out == nullptr）→ 按**实际** runs 精确分配
     * 段表再写一遍 → 落进 e。runs <= 1（连续 BO）连临时 Extent[] 都不分配。 */
    static Result WalkPages(IOMemoryDescriptor *md, BYTES bytes, UINT64 pa_limit, Entry *e);
    /* 释放 descriptor：`complete()` 失败时**只记日志、不 release**（隔离泄漏，
     * 对齐上游 NativeAdrenoMemory.cpp:492-495：宁可漏一块内存，也不在页还被映射时
     * 把 descriptor 还给 allocator）。返回 true = 已 release。 */
    static bool ReleaseEntryDescriptor(Entry *e);
    /* 只释放段表本身（没有任何物理内存归它所有：页属于 descriptor/vm_object）。 */
    static VOID   FreeExtents(Entry *e);
    /* 多段 SMMU 映射：逐段一次 MapUnpriv；失败时回滚已建的部分。
     * 段表**副本**（调用方在锁内拷好、锁外传入）：arena 元数据不出临界区，
     * 避免“SMMU 锁内读 arena”与 Free 的 arena→SMMU 顺序形成反向锁。 */
    Result MapExtents(const Extent *segs, UINT32 count, UINT64 iova,
                      UINT32 writeback, UINT32 shareability);
#endif
    GpuSmmu *smmu_ = nullptr;
    /* 段校验用的物理地址位宽（`Init` 的第二参数，默认 kOutputBits）。 */
    UINT32 output_bits_ = kOutputBits;
    /* F3/C2：元数据锁（`#ifdef DAGU_GPU_KERNEL`，IOLockAlloc/Free，Init 里建）。
     * 用不透明指针而不是 IOLock*：host 构建没有 IOKit，头文件也不该拖进 IOLock。 */
    [[maybe_unused]] void *lock_ = nullptr;
    Entry entries_[kMaxBo]{};
    UINT32 generations_[kMaxBo]{};
    [[maybe_unused]] UINT64 next_kernel_iova_ = kBoWindowIova + kBoWindowBytes;   /* 向下分配 */
    UINT32 live_ = 0;
};

} // namespace dagu_gpu
#endif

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
 * GAP-22 Phase 2：**每进程地址空间**。`Map(..., vm_id)` 把 BO 映射进某个 VM 的页表
 * （默认 kKernelVm 保持旧行为），重叠检查只在同一 VM 内比较，Unmap/Free 一律走
 * `UnmapVm(e.vm_id, …)` —— 单个进程的映射变更只发 TLBIASID，绝不用 TLBIALL 打断别人。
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
#include "A650Abi.h"
#include "GpuSmmu.h"
#include "GpuTypes.h"

#ifdef DAGU_GPU_KERNEL
class IOMemoryDescriptor;   /* 全局类型的前向声明：**不要**写成 `struct IOMemoryDescriptor`
                             * —— 在命名空间内写 `struct X` 会新建一个 dagu_gpu::X，
                             * 把全局类遮蔽掉（曾导致 clientMemoryForType 不再匹配基类虚函数）。 */
#endif

namespace dagu_gpu {

/* ---- v116：manifest 的**单条只读访问描述** -----------------------------------
 * 方法 19（SubmitManifest）把"这一次提交里每个 BO 的哪一段、要读还是要写、以及
 * CPU 侧改过这批字节的种子标签"一次性告诉我们。这里只搬 ABI 记录里需要的字段，
 * **不带任何指针/所有权**，所以它既能在栈上放几个、也能挂在
 * `AGXDeviceUserClient` 的成员缓冲上（40 条 = 1280 B，绝不放内核栈）。
 *
 * 语义与官方 NativeAdrenoSubmitManifest 的 entry 逐项对应：
 *   handle        —— 客户端给的 BO 句柄（= arena 的 handle，含 generation）；
 *   offset_pages  —— 从 BO 基址起的页偏移；
 *   page_count    —— 覆盖页数（0 表示"没有区间"，调用方按不命中处理）；
 *   access        —— bit0 = READ（GPU 读，CPU 写要可见）、bit1 = WRITE（GPU 写，
 *                    退休后要让 CPU 看见）；
 *   cpu_tag       —— CPU 侧"这批字节被谁改过"的种子标签，0 = 未跟踪。
 *
 * 为什么单独一个结构：cache 维护的**唯一**判据是"这次提交碰了哪些字节"，
 * 而 `SubmitBuffer`（IB 列表）说的是"CP 要取指哪些字节"，两者不是一回事
 * （纹理读、scanout 写都不会出现在 IB 列表里）。 */
struct ScopedAccess {
    UINT64 handle;
    UINT32 offset_pages;
    UINT32 page_count;
    UINT8  access;   /* bit0=READ, bit1=WRITE */
    UINT64 cpu_tag;  /* 0=未跟踪 */
};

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
     * writeback / shareability 原样透传给 SMMU 叶子（GAP-10：LeafUnprivFor）。
     *
     * **GAP-22 Phase 2：vm_id** —— 映射落到哪个地址空间（A650Smmu 的 VM）。
     * 默认 kKernelVm 保持所有既有调用点/单测的行为不变。两个语义变化：
     *   - 重叠检查只与**同一个 vm_id** 的条目比较：VM 16 与 VM 17 同时映射
     *     0x80000000 必须全部放行（每进程独享完整 2 GiB VA），
     *     同一 VM 内重叠仍然拒绝（保留 fl27/C6 回归用例）；
     *   - 解除映射（Unmap / Free / ReleaseAllFor）走 UnmapVm(e.vm_id, …)，即
     *     单进程只发 TLBIASID。 */
    Result Map(UINT64 handle, UINT64 iova, UINT32 permissions, UINT32 writeback,
               UINT32 shareability, const VOID *owner = nullptr,
               UINT64 window_iova = kBoWindowIova, BYTES window_bytes = kBoWindowBytes,
               UINT32 vm_id = kKernelVm);
    /* 取消映射（保留物理内存，可再次 Map 到别处）。 */
    Result Unmap(UINT64 handle, const VOID *owner = nullptr);
    /* 该 BO 属于哪个地址空间（不存在/归属不符返回 kKernelVm）。Submit 侧用它把
     * "IB 必须落在本连接自己的 VM 里"这条判据钉死：BO 是 A 的、提交走 B 的 VM
     * 等于让 CP 在 B 的页表里取 A 的 VA（翻译失败或读到 B 的页）。 */
    UINT32 VmOf(UINT64 handle, const VOID *owner = nullptr);
    /* BO 的物理基址（单段 BO 的 `pa`；多段 BO 返回第一段的 pa）。**只给内核自检
     * 用**（GAP-22 Phase 2 的开机隔离自检要把同一块物理页映射进两个进程 VM 的
     * 同一个 VA）。正常路径不要用它：映射一律走 Map()，PA 不应泄漏到调用方。 */
    Result PaOf(UINT64 handle, UINT64 *pa, const VOID *owner = nullptr);

    /* 对指定 BO 的物理页执行 CPU D-cache clean+invalidate（dc civac + dsb sy）。
     * AllocMapped(Contig) 返回的 getBytesNoCopy() 是普通可缓存内核视图，而 GPU PTE
     * 用非缓存（writeback=0）：CPU 写完 IB / 读回 GPU 写入前必须显式刷清 cache，
     * 否则 GPU 读到全 0 IB（CP_OPCODE_ERROR 挂死）或 CPU 读回旧缓存值。host 为空操作。 */
    Result MaintainCache(UINT64 handle, const VOID *owner = nullptr);

    /* GPU 提交完成后，对归属 `owner` 的所有已映射非一致可写导入 BO（如 scanout IOSurface）
     * 执行 CPU D-cache clean+invalidate（dc civac + dsb sy），确保 CPU / 显示读取到
     * GPU 写入 DRAM 的最新像素。host 构建为空操作。 */
    VOID AcquireImportedWritesFor(const VOID *owner);

    /* ---- v116 Phase 2：按 manifest 的**子区间**做定向 cache 维护 ----------------
     *
     * v115b 真机 Perfetto 的头号瓶颈：`CacheMaint` 在 3.3 s 窗口里占 2.63 s（85%+），
     * 根源是旧 `AcquireImportedWritesFor` 对客户端**全部** 8~17 个导入 IOSurface
     * 无条件整块 `dc civac`，且被 Submit + 3~4 次 WaitFence 反复调用。真机上
     * backboardd 一次提交只碰 1~2 个表面、每个表面只有几十~几百 KB 的脏区间，
     * 其余全是纯 READ 的壁纸/图标纹理 —— 它们一个字节都不用刷。
     *
     * 两个新入口都保留旧的 `AcquireImportedWritesFor(owner)` 作为 `!complete` 时的
     * 完整回退路径（客户端不发 manifest / manifest 自报不完整 ⇒ 行为与 v115b 完全一致）。 */

    /* Submit **之前**调用：把 CPU 写过的字节刷到 DRAM 给 GPU 读。
     *
     * 只处理 `accesses[]` 里命中（`handle == e.handle` 且 `access & 3`）的 BO，
     * 合并命中区间成 `[min_lo, max_hi)`；未命中的 BO **一个字节都不碰**
     * （累加 `cache_skips_`：壁纸/图标/纯 READ 纹理全走这条）。
     *
     * `has_cpu_tags` 为真且 manifest 带 `cpu_tag` 时启用 Seed-Skip：
     * 同一个 BO、同一个 tag、且这次要刷的页区间已被上次刷过的
     * `[cleaned_lo_page, cleaned_hi_page]` 完全覆盖、且 GPU 这次**不写**它 ⇒
     * 说明这批字节从上次刷完至今没人改过，直接跳过（再累加 `cache_skips_`）。
     * 这正是 120 fps 下"逐帧反复提交同一个表面"的主要浪费来源。
     *
     * 铁律（v115 panic 的教训）：锁外刷 cache 只允许通过 `Entry::maint_pins`
     * 租借 + `e.extents` 完成，**绝不** `MaintainByDescriptor`、**绝不**在锁外
     * `getPhysicalSegment()`。 */
    VOID PublishImportedScoped(const VOID *owner, const ScopedAccess *accesses,
                               UINT32 count, BOOL complete, BOOL has_cpu_tags);

    /* GPU 写退休**之后**调用：让 CPU 看到 GPU 写进 DRAM 的字节。
     *
     * **只处理 `access & 2u`（GPU WRITE）的 BO** —— 纯 READ 的纹理/壁纸/图标
     * 100% 跳过（累加 `cache_skips_`）；这是与上面那个入口互补的另一半节省。
     * 命中条目递增 `surface_gen`（供方法 20 `GetSurfaceGen`）。`last_cleaned_cpu_tag`
     * 的处置由 `dagu-gpu-keep-clean-tag` 决定（v118 起默认 1）：
     *   - =1（默认）：`dc civac` 之后**保留** tag，并把这次刷过的区间并进
     *     `[cleaned_lo_page, cleaned_hi_page]` —— `dc civac` = clean + invalidate，
     *     执行完这段字节在 CPU cache 里既没有脏行也没有残留行，所以"同 tag ⇒ 没脏"
     *     的断言成立，下一帧同一个 seed 才能真的命中 Seed-Skip；
     *   - =0：无条件清 0，精确回退 v117 语义（旧注释描述的就是这一支：v117 里
     *     acquire 每次都清零，Seed-Skip 在 acquire 侧因此永远失效，每帧多一次 clean）。
     * 无论哪一支，tag 变了／cpu_tag == 0（未跟踪）都必须照刷。 */
    VOID AcquireImportedScoped(const VOID *owner, const ScopedAccess *accesses,
                               UINT32 count, BOOL complete);

    /* 方法 20：本连接某笔 BO 的表面代际（每次 GPU 写退休 +1）。
     * 未找到 / 归属不符返回 0（客户端按"未知"处理，不报错 —— 官方语义允许）。 */
    Result SurfaceGen(const VOID *owner, UINT64 handle, UINT64 *gen_out);

    /* v116 遥测：累计的定向维护次数与跳过次数（原子读，锁外可调）。 */
    VOID CacheMaintStats(UINT64 *flushes, UINT64 *skips);

    /* `dagu-gpu-manifest-seed`（默认 1）：Seed-Skip 是否启用。首次调用时读 boot-arg，
     * 无 boot-arg 时保持默认开启。 */
    BOOL SeedSkipEnabled();

    /* 子区间维护：只对 `[byte_off, byte_off + byte_len)` 覆盖到的物理段做
     * `dc civac` + `dsb sy`。支持：
     *   - 全范围（byte_off == 0 && byte_len == total_bytes）；
     *   - 子区间（按段裁剪，段内再按 4 KiB 圆整到页边界）；
     *   - `extents == nullptr` 的单段 BO（用 base_pa/total_bytes 描述）。
     * host 构建为空操作（没有 phystokv）。 */
    static VOID MaintainSpansRange(const Extent *extents, UINT32 count, UINT64 base_pa,
                                   UINT64 total_bytes, UINT64 byte_off, UINT64 byte_len);

    /* 释放一笔 BO。
     *  - `leases > 0`（客户端走了 never_unmap 直接 BoFree）⇒ **先把 iova 交还**（锁内摘
     *    iova、锁外 smmu_->Unmap，保留 fl27 的防 VA 重叠机制），内存留到映射消失，
     *    返回 Busy。`owner == nullptr`（内核回收路径）时同时标记 orphaned。
     *  - 否则摘槽 → 锁外：Unmap → `complete()`（失败则**隔离泄漏、绝不 release**，
     *    对齐上游 NativeAdrenoMemory.cpp:492-495）→ `release()` → 释放段表。
     * 不再有 `getRetainCount() > 1` 作为释放门禁。 */
    Result Free(UINT64 handle, const VOID *owner = nullptr);

    /* ---- v120（Wave 3-T1）：非阻塞 BoFree 的 per-BO fence 锁存与安全守卫 ----
     * 在 arena 锁内判定这笔 BO 现在能不能安全拆表/释放，是 BoFree 非阻塞化的唯一判据：
     *   - 未找到 / owner 不匹配 → Argument；
     *   - 从未映射（mapped == false，如 darwin_map_failure 新建 BO）→ 允许立即释放；
     *   - clientLastFence 与 free_fence 都为 0 → 没有在途 GPU 工作，允许释放；
     *   - need = (free_fence != 0) ? free_fence : clientLastFence；若 fence 已知且
     *     retiredFence >= need → 允许释放；
     *   - 否则：首次遇到时把 clientLastFence 锁存进 free_fence（防止后续新帧把
     *     clientLastFence 推高而饿死这笔 BO），返回 Busy，调用方必须立刻重试而非阻塞。
     * 成功返回时 `*outNeedFence` 写入本 BO 所需的退休 fence（无 fence 需求时为 0）。
     * v121 合同修正：这里的 Busy 只表示"这一轮还不能拆表"，**不**表示 BO 已归内核
     * 所有 —— BO 仍是活对象、所有权未交出。客户端随后通过 Map / Lease /
     * DescriptorForToken / Lookup(Many) / HandleForToken / CpuToken / Mapping /
     * Descriptor 合法复用它时，这些路径在**同一把锁内**清除 free_fence（revive），
     * 之后再次 BoFree 会按新的 clientLastFence 重新锁存。free_fence 只是 BoFree
     * 重试闸门：没有任何后台 reaper 因它自动销毁未再次 Free 的 BO（Free /
     * ReleaseAllFor / ReapOrphans 都不读它；后两者只处理关闭/孤立的 BO）。 */
    Result CheckOrLatchFree(UINT64 handle, const VOID *owner, UINT32 clientLastFence,
                            BOOL fenceKnown, UINT32 retiredFence, UINT32 *outNeedFence);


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
    /* Submit 的**批量**校验（v115）：一次加锁把 N 个 IB 的归属 / 地址空间 / BO 区间
     * 全查完，`out_iovas` / `out_lens` 按输入顺序填。
     *
     * `bufs[i]` 就是客户端发来的 {handle, iova, bytes} 原样记录：
     *   - handle 必须存在且归属 owner（语义与 Lookup 完全一致）；
     *   - BO 必须落在 `want_vm` 这个地址空间里（IB 只能在本连接自己的页表里取指，
     *     否则 CP 会在 B 的页表里取 A 的 VA：要么 SMMU TF 挂死，要么读到别人的显存）；
     *   - bytes 非 0、4 字节对齐；[iova, iova+bytes) 必须完全被该 BO 的
     *     [BO 基址, BO 基址+BO 字节数) 覆盖（客户端发的是"BO 基址 + 块内偏移"）。
     * 全部通过才填 out_iovas[i]（= 客户端请求的块起点，CP 真正要取的 IOVA）与
     * out_lens[i]（块长）；任一不满足整体返回 Argument —— 调用方必须整笔提交失败，
     * 不能挑着校验。调用者保证两个输出数组各至少 count 个元素。
     *
     * v115 为什么改签名：旧版把 BO 基址/BO 长度/vm_id 三个数组输出回调用方，光这三
     * 个临时数组就是 handles[128]×8 + bo_bytes[128]×8 + bo_vms[128]×4 = **2.5 KiB**
     * 内核栈（XNU arm64 内核栈只有 16 KiB）。区间校验在同一把锁里做掉之后，调用方
     * 只需要 vas/lens（128×8 + 128×4 = 1.5 KiB）。语义不变：仍然一次加锁、仍然
     * 要么整批通过、要么整笔拒绝。 */
    Result LookupMany(const abi::SubmitBuffer *bufs, UINT32 count, const VOID *owner,
                      UINT32 want_vm, UINT64 *out_iovas, UINT32 *out_lens);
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
    /* v116 host 单测入口：把一条宿主条目伪装成"可写、非一致、已导入"的 BO（带 pa），
     * 让随后真正的 Map() 命中 `needs_cache_maint` 分支（iova + care 索引），从而可以
     * 驱动 PublishImportedScoped / AcquireImportedScoped 的**完整决策**（子区间命中、
     * Seed-Skip、surface_gen）。纯元数据，不分配任何物理页；host 的
     * MaintainSpansRange 是空操作，所以这里绝不会碰真内存。产品代码不得调用。 */
    Result ScopedSeedForTest(BYTES bytes, const VOID *owner, UINT64 pa, UINT64 *handle);
    /* ---- v115：`care_` 活跃槽位索引的可观测面（host 单测专用）----
     * `care_` 只登记"已映射进 GPU 且需要 CPU D-cache 维护"的条目，而 host 构建没有
     * BoImport 路径（`needs_cache_maint` 恒 false），真实登记点在 host 上不可达。
     * 这两个入口让 swap-remove 的四个不变式（登记 / 去重 / 换位 / 摘除）可以在 host
     * 上直接钉住，纯元数据操作，不碰任何物理页。产品代码不得调用。 */
    UINT32 CareCountForTest() const { return care_count_; }
    BOOL CareHasHandleForTest(UINT64 handle) const
    {
        for (UINT32 i = 0; i < care_count_; ++i) {
            if (entries_[care_slots_[i]].handle == handle) return true;
        }
        return false;
    }
    VOID CareSeedForTest(UINT64 handle, BOOL on)
    {
        for (UINT32 i = 0; i < kMaxBo; ++i) {
            if (entries_[i].handle != handle) continue;
            if (on) {
                CareAddLocked(i);
            } else {
                CareRemoveLocked(i);
            }
            return;
        }
    }
    /* ---- v119：owner_uncached 判据的可观测面（host 单测专用）----
     * `dagu-gpu-uncached-gate` 的**输入**在 host 上只能靠 PagesUncachedSetForTest()
     * 注入（host 没有 pmap），所以判据的**输出**必须能直接读：否则"混合页 fail-closed"
     * 与"gate=0 精确回退 v118"这两条断言只能从 care_ 的副作用里猜。
     * 两个字段都是 Map 锁内写一次的纯元数据，产品代码不得调用。 */
    BOOL NeedsCacheMaintForTest(UINT64 handle) const
    {
        for (UINT32 i = 0; i < kMaxBo; ++i) {
            if (entries_[i].handle == handle) return entries_[i].needs_cache_maint;
        }
        return false;
    }
    BOOL OwnerUncachedForTest(UINT64 handle) const
    {
        for (UINT32 i = 0; i < kMaxBo; ++i) {
            if (entries_[i].handle == handle) return entries_[i].owner_uncached;
        }
        return false;
    }
    /* ---- v115b：`maint_pins` 的注入 / 读取面（host 单测专用）----
     * 真机上 `maint_pins` 只由 AcquireImportedWritesFor 在**锁内** ++/--，而该函数整段
     * 在 `#ifdef DAGU_GPU_KERNEL` 里，host 构建根本没有这条路径。没有注入面就无法
     * 钉住“maint_pins > 0 时 Free/Unmap 必须返回 Busy 且不销毁条目”这条并发契约
     * （v115 的 panic 正是它被破）。纯元数据，不碰任何物理页。产品代码不得调用。 */
    UINT32 MaintPinsForTest(UINT64 handle) const
    {
        for (UINT32 i = 0; i < kMaxBo; ++i) {
            if (entries_[i].handle == handle) return entries_[i].maint_pins;
        }
        return 0;
    }
    Result MaintPinSeedForTest(UINT64 handle, UINT32 pins)
    {
        for (UINT32 i = 0; i < kMaxBo; ++i) {
            if (entries_[i].handle != handle) continue;
            entries_[i].maint_pins = pins;
            return Result::Ok;
        }
        return Result::Argument;
    }
    /* ---- v121：free_fence 可观测面 + DescriptorForToken 门禁（host 单测专用）----
     * host 没有 IOKit，DescriptorForToken 整段在 #ifdef DAGU_GPU_KERNEL 里；但它的
     * 元数据门禁 TokenGateLocked 是纯逻辑，两种构建共用同一份实现。这里直接调用
     * 那份实现，确保"复用后 free_fence 清零 ⇒ token 门禁放行"在 host 上也能被钉住。
     * 产品代码不得调用。 */
    UINT32 FreeFenceForTest(UINT64 handle) const
    {
        for (UINT32 i = 0; i < kMaxBo; ++i) {
            if (entries_[i].handle == handle) return entries_[i].free_fence;
        }
        return 0;
    }
    BOOL TokenGateForTest(UINT32 token, const VOID *owner)
    {
        UINT32 slot = 0;
        BOOL denied = false;
        const VOID *holder = nullptr;
        LockAcquire();
        const BOOL ok = TokenGateLocked(token, owner, &slot, &denied, &holder);
        LockRelease();
        (void)slot;
        (void)denied;
        (void)holder;
        return ok;
    }
#endif

private:
    /* 物理内存的**背衬**（谁持有这些页）：决定释放路径，也决定 Free 会不会有
     * `IOFreeContiguous`（v110 起：永不）。 */
    struct Entry {
        enum class Backing : UINT8 { None = 0, System = 1, Contig = 2, Imported = 3 };

        UINT64 handle = 0;      /* 0 = 空槽 */
        UINT32 token = 0;       /* CPU 映射 token（slot + 1） */
        UINT64 iova = 0;        /* 0 = 未映射 */

        /* v120：是否曾成功映射进 GPU（Map 成功时锁存 1，Unmap 不清零；只在清槽/新条目
         * 时归零）。free_fence 判定用它区分“从未映射”（如 darwin_map_failure 新建 BO
         * 未映射即释放）与“映射过、GPU 可能访问过”——后者必须等 fence 退休。 */
        bool   mapped = false;
        /* v120：首次 BoFree 判定需要等待时锁存的 retirement fence（0 = 未锁存）。
         * 锁存后不再被新的 clientLastFence 覆盖，保证这笔 BO 不会因后续帧推进
         * clientLastFence 而永远等不到 retired >= need。
         * v121：它只是 BoFree 重试闸门，不是销毁标记；BO 被客户端合法复用
         * （Map / Lease / token 门禁 / Lookup(Many) / ...）时在锁内清零（revive）。 */
        UINT32 free_fence = 0;
        /* GAP-22 Phase 2：这笔 BO 映射在哪个 VM 的地址空间里（默认 kKernelVm =
         * 无 VM 语义的后端/内核窗）。Unmap 必须带着它走 UnmapVm，否则会去拆
         * 另一张（甚至已经不存在的）页表。 */
        UINT32 vm_id = kKernelVm;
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
        /* ---- v119：这笔 BO 的页是不是**全部**非可缓存 ----
         * 移植上游 Adreno740 `NativeAdrenoPagesUncached()`（NativeAdrenoCpu.cpp:28-41）
         * 的结论：Map 时锁外逐页探一次（全 BO 4000 页都是 write-combined 时，
         * `dc civac` 一个字节都不需要刷，正是每帧 1.56 ms `CacheMaintAcq` 的来源）。
         * 纯诊断字段：真正的维护决策看 `needs_cache_maint`，这里只记录判据输入，
         * 让 msgbuf / 单测能区分"判成可缓存"与"gate 关掉"。
         * fail-closed：只要有一页可缓存就是 false；`Entry{}` 清零。 */
        bool   owner_uncached = false;
        /* ---- v115b：cache 维护期间对“段表 + 已钉物理页”的租借计数 ----
         * `AcquireImportedWritesFor` 的锁外维护阶段只持有 `extents` 指针与物理页快照，
         * **不** `descriptor->retain()`：retain 只保 C++ 对象、不保 `prepare()` 的钉页
         * 计数 —— v115 真机正是因此 panic：锁外 `MaintainByDescriptor` 调
         * `getPhysicalSegment` 时并发 Free 已 `complete()` 解钉，立刻
         * `IOGMD: not wired for the IODMACommand @IOMemoryDescriptor.cpp:3252`。
         * 正确做法：>0 时 Free / Unmap / ReapOrphans 一律返回 Busy —— 不摘槽、
         * 不 `FreeExtents`、不 `complete()`，锁外那段读到的一定是活着的段表与页。
         * 只在锁内 ++/--（AcquireImportedWritesFor），清槽与 InsertEntry 时置 0。 */
        UINT32 maint_pins = 0;
        /* ---- v116：Seed-Skip 的"上次刷过的区间"与表面代际 ----
         * `last_cleaned_cpu_tag` 是**上一次真的做过 dc civac 时**客户端给的 cpu_tag，
         * `[cleaned_lo_page, cleaned_hi_page]` 是那次刷过的页区间（闭区间、页号是
         * BO 内偏移）。三者一起回答一个只有 manifest 才能回答的问题：
         *   "这次要刷的这批字节，从我上次刷完到现在，有没有被 CPU 改过？"
         * tag 相同且区间被覆盖 ⇒ 没改过 ⇒ 再刷一遍纯属浪费（120 fps 下正是主要开销）。
         * 语义与官方 NativeAdrenoVm.cpp:716-743 的 last_cleaned_cpu_tag/cleaned_lo_page/
         * cleaned_hi_page 一一对应，包括"不相交的子区间就整体替换、不夸大覆盖范围"。
         * 清槽 / InsertEntry / SeedHostTestEntry 一律清 0（新 BO 没有任何"已刷过"
         * 的历史，第一次必须老老实实刷）。
         * `surface_gen`：每次 GPU 写退休 +1，方法 20（GetSurfaceGen）读它。放在
         * Entry 里而不是单独一张表，是因为它就是这笔 BO 的属性，清槽时自然归零。 */
        UINT64 last_cleaned_cpu_tag = 0;
        UINT32 cleaned_lo_page = 0;
        UINT32 cleaned_hi_page = 0;
        UINT64 surface_gen = 0;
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

    /* v121：DescriptorForToken 的纯元数据门禁（token→slot、归属、租约、unreleasable）。
     * 调用方须持锁；成功时 revive（清 free_fence）并把 token-1 写进 `*outSlot`。
     * 与 host 单测的 TokenGateForTest 共用同一份实现，避免测试与产品路径分叉。 */
    BOOL TokenGateLocked(UINT32 token, const VOID *owner, UINT32 *outSlot,
                         BOOL *outDenied, const VOID **outHolder);

    /* CPU D-cache 物理页维护（dc civac via phystokv + dsb sy）；host 构建为空操作。 */
    static VOID MaintainSpans(const Extent *segs, UINT32 seg_count, UINT64 pa, BYTES bytes);
    static VOID MaintainEntryCache(const Entry &e);

    /* ---- P0：`care_` 活跃槽位索引（把 AcquireImportedWritesFor 的 O(kMaxBo) 降成
     * O(care_count_)，典型 1–4 个）----
     * 语义：只有"已映射进 GPU 且需要 CPU D-cache 维护"的条目在册。登记/摘除都只在
     * 持锁的元数据区做 O(1)（swap-remove），并把槽位自身的位置缓存在 care_pos_，
     * 摘除不需要扫描。所有调用点都已在锁内，故这些函数**不加锁**（名字带 Locked）。 */
    static constexpr UINT16 kNoCare = 0xFFFFu;
    VOID CareAddLocked(UINT32 slot);
    VOID CareRemoveLocked(UINT32 slot);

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
                      UINT32 writeback, UINT32 shareability, UINT32 vm_id);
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
    /* 活跃 `care` 槽位表（见 CareAddLocked）：care_slots_[0..care_count_) 是槽号，
     * care_pos_[slot] 是它在里面的下标（kNoCare = 不在册）。4 KiB + 4 KiB BSS，
     * 相对每 BO 元数据可以忽略。 */
    UINT16 care_slots_[kMaxBo]{};
    UINT16 care_pos_[kMaxBo]{};
    UINT32 care_count_ = 0;
    /* ---- v116 遥测：定向维护 vs 跳过（原子读写，锁外可读）----
     * `cache_flushes_` = 真的做了 dc civac 的 BO 次数；`cache_skips_` = 因为
     * "没命中 manifest / 纯 READ / Seed-Skip 命中"而一个字节都没碰的 BO 次数。
     * 两者的比值就是 v116 相对 v115b 省下的比例（Perfetto 上的直接对照）。 */
    UINT64 cache_flushes_ = 0;
    UINT64 cache_skips_ = 0;
    /* `dagu-gpu-manifest-seed`（默认开）：Seed-Skip 开关与其"只读一次"的门闩。
     * 读 boot-arg 是幂等且极便宜的，门闩只为了避免锁外并发首读时反复解析字符串。 */
    BOOL seed_skip_ = true;
    BOOL seed_skip_known_ = false;
};

} // namespace dagu_gpu
#endif

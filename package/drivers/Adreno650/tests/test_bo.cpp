/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* BO arena domain: lifetime, extents, maint_pins, SubmitManifest (Seed-Skip),
 * SurfaceGen and cache maintenance.
 *
 * Split out of the former tests/gpu_host_tests.cpp (Phase 3, pure structure move);
 * every case and assertion is unchanged.
 */
#include "test_common.h"

/* A650BoCache.cpp 的 host-only 开关注入（设备构建不编译那个入口）：强制 v118 的
 * `dagu-gpu-keep-clean-tag`。设备上它只由 boot-arg 决定、开机读一次，而 host 的 PE
 * 桩恒答"不存在"，没有它就没法给"=0 精确回退 v117"那一半写反向断言。 */
namespace dagu_gpu {
VOID KeepCleanTagSetForTest(INT32 on);
/* v119：`dagu-gpu-uncached-gate` 的强制开关与页属性钩子（A650BoArena.cpp 的 host-only
 * 入口，设备构建不编译）。设备上前者只由 boot-arg 决定、后者就是 pmap 本身。 */
VOID UncachedGateSetForTest(INT32 on);
VOID PagesUncachedSetForTest(BOOL (*fn)(UINT64 pa, UINT64 bytes, UINT32 *attr_out));
}

/* The page table is only observable through Alloc/Map/Free/Root/RootPa: the
 * class has no Lookup(iova), so this asserts the mapper's contract (validation,
 * table shape, remap, release) instead of decoding descriptor pointers the way
 * the old reinterpret_cast walk did. */
/* A2 收敛后的单一来源契约：这些值一旦散落回各文件，就会出现"改一处忘另一处"
 * 的映射/使用者不一致（真机表现为设备访问未映射地址）。 */
/* BO arena 的地址空间契约：窗口必须落在已验证可翻译的 L1[1]，且与 CP 的块不重叠。
 * 这里只检查常量与参数校验（host 上不分配物理内存）。 */
static VOID A650BoArenaContract()
{
    using namespace dagu_gpu;
    Check((A650BoArena::kBoWindowIova >> 30) == 1ull, "bo window lives in L1[1]");
    Check(A650BoArena::kBoWindowIova >= 0x70000000ull, "bo window starts above cp buffers");
    Check(A650BoArena::kBoWindowIova + A650BoArena::kBoWindowBytes <= 0x80000000ull,
          "bo window stays inside L1[1]");
    Check(A650BoArena::kMaxBoShift == 28, "single BO cap is 256 MiB");

    /* ---- BO 粒度契约（R1 根因，2026-12-04）----
     * 内核页是 4 KiB，BO 字节数必须**原样**使用：客户端请求 0x5000 就分配 0x5000。
     * 旧的 `kAllocAlign = 0x4000` 把 0x5000 静默圆成 0x8000，而 Turnip 的 VA 树只切走 0x5000
     * （`tu_knl_darwin.cc:713/716` 用 `os_page_size` 对齐，fl34 的 `0x70005000` 证明它是 4096），
     * 于是下一笔 BO 必然撞出 overlap=0x3000。这里的用例就是“不再静默膨胀”的回归锁。 */
    Check(A650BoArena::kMinAlignLog2 == 12 && A650BoArena::kMaxAlignLog2 == 24,
          "bo align range is 4 KiB..16 MiB");
    Check(A650BoArena::ValidateAlloc(0, 12) == Result::Argument, "alloc rejects zero bytes");
    Check(A650BoArena::ValidateAlloc(0x1001, 12) == Result::Argument,
          "alloc rejects non-4K bytes instead of rounding up");
    Check(A650BoArena::ValidateAlloc(0x1000 | 0x800, 12) == Result::Argument,
          "alloc rejects 4K+2K (would round to 8K)");
    Check(A650BoArena::ValidateAlloc((1ull << A650BoArena::kMaxBoShift) + 0x1000, 12) ==
              Result::Argument,
          "alloc rejects bytes above the single-BO cap");
    Check(A650BoArena::ValidateAlloc(1ull << A650BoArena::kMaxBoShift, 12) == Result::Ok,
          "alloc accepts exactly the single-BO cap");
    Check(A650BoArena::ValidateAlloc(0x1000, 11) == Result::Argument,
          "alloc rejects align_log2 below 12");
    Check(A650BoArena::ValidateAlloc(0x1000, 25) == Result::Argument,
          "alloc rejects align_log2 above 24");
    Check(A650BoArena::ValidateAlloc(0x1000, 12) == Result::Ok, "4 KiB BO is legal");
    /* ★ 关键用例：20 KiB（不是 16 KiB 的整数倍）必须被接受，且分配字节数等于请求值。 */
    Check(A650BoArena::ValidateAlloc(0x5000, 12) == Result::Ok,
          "20 KiB BO is legal (0x5000 must NOT be rounded to 0x8000)");
    Check(A650BoArena::ValidateAlloc(0x20000, 24) == Result::Ok, "128 KiB BO with 16 MiB align is legal");

    A650BoArena arena;
    UINT64 handle = 0;
    UINT64 va = 0;
    Check(!arena.Ready(), "arena not ready before Init");
    Check(arena.Init(nullptr) == Result::Argument, "arena rejects null smmu");
    Check(arena.Alloc(0x1000, 12, 1, &handle) == Result::Argument, "alloc rejected while not ready");
    Check(arena.Free(0) == Result::Argument, "free rejects token 0");
    Check(arena.Lookup(1, &va, nullptr) == Result::Argument, "unknown handle is not found");

    /* ---- 归属粒度契约：连接实例，不是 pid（G2 / fl36）----
     * 真机证据：同一个 backboardd 先建长寿命 `open#5`（0x4147，持有 BoMap/BoCpuMap
     * 所需的全部 BO），随后反复开关 0-call 短连接 `open#6/#7/#8`
     * （0x41476814 / 0x41476802 / 0x41476803）。按 pid 回收时，短连接的 clientClose
     * 把长连接的 BO 一起 Free 掉 ⇒ 长连接的下一次 BoCpuMap/BoMap 拿到
     * `0xe00002c2 BadArgument`（`map refused (unknown handle)`）⇒ `SIGABRT`（xstat=0x6）。
     * 这里的用例锁住新签名的边界：`owner_client == nullptr` 的内核内部缓冲永不回收，
     * 且"该连接名下没有 BO"时必须返回 0 —— pid 相同不能成为回收理由。 */
    Check(arena.ReleaseAllFor(nullptr) == 0,
          "ReleaseAllFor(nullptr) releases nothing (kernel-internal buffers are unowned)");
    Check(arena.ReleaseAllFor(nullptr, 58) == 0,
          "ReleaseAllFor(nullptr, pid) still releases nothing (pid must not gate ownership)");
    Check(arena.ReleaseAllFor(&arena, 58) == 0,
          "ReleaseAllFor of a client that owns no BO releases nothing");
    Check(arena.ReleaseAllFor(&va, 58) == 0,
          "ReleaseAllFor of another client instance releases nothing");
    /* 空/未知 handle 的 SetOwner 必须是无操作（不越界、不改别人的槽）。 */
    arena.SetOwner(0, &arena, 58);
    arena.SetOwner(1, &arena, 58);
    Check(arena.ReleaseAllFor(&arena, 58) == 0,
          "SetOwner on unknown handles does not register ownership");
    Check(arena.Live() == 0, "arena stays empty after ownership boundary checks");

    /* ---- F2：跨 owner 操作必须被拒（host 上也能测：不分配物理内存也能走完
     * 归属校验的分支）----
     * 关键用例是 token：token = slot+1 可枚举，旧实现 HandleForToken 不带 owner
     * 就返回 handle ⇒ 任何连接都能把别人 BO 的物理页 IOConnectMapMemory64 进来。 */
    static int ownerA, ownerB;          /* 两个“连接实例”，只当身份用 */
    UINT32 tok = 0;
    Check(arena.HandleForToken(1, &va, &ownerA) == Result::Argument,
          "HandleForToken on an empty arena is refused");
    Check(arena.HandleForToken(0, &va, &ownerA) == Result::Argument, "HandleForToken(0) refused");
    Check(arena.CpuToken(1, &tok, &ownerA) == Result::Argument, "CpuToken with owner on unknown handle refused");
    Check(arena.Free(1, &ownerB) == Result::Argument, "Free with owner on unknown handle refused");
    Check(arena.Unmap(1, &ownerB) == Result::Argument, "Unmap with owner on unknown handle refused");
    Check(arena.Map(1, 0x70000000ull, 1, 1, 3, &ownerA) == Result::Argument,
          "Map with owner on unknown handle refused");
    Check(arena.Lookup(1, &va, nullptr, &ownerA) == Result::Argument,
          "Lookup with owner on unknown handle refused");
    Check(arena.SetMetadata(1, "x", 1, &ownerA) == Result::Argument,
          "SetMetadata with owner on unknown handle refused");
    UINT32 got = 0;
    char text[8] = {0};
    Check(arena.GetMetadata(1, text, sizeof text, &got, &ownerA) == Result::Argument,
          "GetMetadata with owner on unknown handle refused");
#ifdef DAGU_GPU_KERNEL
    {
        IOMemoryDescriptor *md = nullptr;
        Check(arena.Descriptor(1, &md, &ownerA) == Result::Argument,
              "Descriptor with owner on unknown handle refused");
    }
#endif
    /* owner == nullptr 只留给内核自检：同样的未知句柄也是拒绝（不是“放行一切”）。 */
    Check(arena.Free(1, nullptr) == Result::Argument, "Free(nullptr owner) on unknown handle still refused");
    Check(arena.Live() == 0, "F2 refusals do not create entries");

    /* ---- BoImport 参数契约与宿主边界 ---- */
    Check(A650BoArena::ValidateImport(0, 0x1000) == Result::Argument, "import rejects null address");
    Check(A650BoArena::ValidateImport(0x10000, 0) == Result::Argument, "import rejects zero bytes");
    Check(A650BoArena::ValidateImport(0x10001, 0x1000) == Result::Argument,
          "import rejects misaligned address");
    Check(A650BoArena::ValidateImport(0x10000, 0x1001) == Result::Argument,
          "import rejects misaligned bytes");
    Check(A650BoArena::ValidateImport(0x10000, (1ull << A650BoArena::kMaxBoShift) + 0x1000) ==
              Result::Argument,
          "import rejects bytes above single-BO cap");
    Check(A650BoArena::ValidateImport(~0ull - 0xfff, 0x2000) == Result::Argument,
          "import rejects u64 address+bytes overflow");
    Check(A650BoArena::ValidateImport(0x10000, 16ull * 1024 * 1024) == Result::Ok,
          "import accepts 16 MiB IOSurface-sized range");
    Check(A650BoArena::ValidateImport(0x10000, 1ull << A650BoArena::kMaxBoShift) == Result::Ok,
          "import accepts exact single-BO cap");
    Check(!arena.IsImported(0, &ownerA), "IsImported(0) is false");
    Check(!arena.IsImported(1, &ownerA), "IsImported(unknown) is false");
    Check(!arena.IsReadOnly(1, &ownerA), "IsReadOnly(unknown) is false");
    Check(arena.ImportTask(nullptr, 0x10000, 0x1000, &ownerA, &handle) == Result::Argument,
          "ImportTask rejects null task");
    Check(arena.ImportTask(&ownerA, 0x10000, 0x1000, &ownerA, &handle) == Result::Argument,
          "ImportTask rejected while arena not ready");
}

/* ---- 并发 BoMap 的重叠判定（2026-12-08 真机缺陷）----
 * 同一连接两个线程并发 BoMap 时，忙态兄弟 BO 的 iova 还是 0，而旧代码用**本次请求的**
 * iova 顶替它的区间起点 ⇒ `iova < iova + other_bytes && iova < req_end` 恒真，地址
 * 毫不相干的并发 Map 也被拒成 kIOReturnBadArgument；真机 6 次 `other_busy=1` 中有
 * 3 次在 13–64 ms 内直接把 backboardd / SpringBoard 打崩（SIGSEGV xstat=0xb）。
 * 修复后忙态条目读它自己的 `pending_iova`。
 *
 * host 上没有 IOKit（Alloc/ImportTask 不可用），所以用 SeedHostTestEntry 只登记元数据
 * 条目；时序用“SMMU 回调里重入 arena.Map”复现：外层 Map 已在锁内置好 busy +
 * pending_iova 并释放了锁，此刻才调 MapUnprivAttrs —— 这正是真机里第二个线程看到
 * 的那个窗口，不需要真线程就能把判据钉死。 */
class ReentrantSmmu final : public GpuSmmu {
public:
    using Hook = VOID (*)(VOID *cookie);
    Result Probe(const GpuPlatformData &) override { return Result::Ok; }
    Result Start() override { return Result::Ok; }
    Result InitContext() override { return Result::Ok; }
    Result Map(UINT64, UINT64, BYTES) override
    {
        ++maps;
        return Result::Ok;
    }
    Result MapUnprivAttrs(UINT64, UINT64, BYTES, UINT32, UINT32) override
    {
        ++maps;
        /* 只重入一次：内层 Map 也会走到这里，再重入就是无限递归。 */
        if (Hook h = hook) {
            hook = nullptr;
            h(cookie);
        }
        return Result::Ok;   /* 外层自己的映射永远成功：判定只看重入进去那次的结果 */
    }
    /* 与 Map 同一个钩子语义，但挂在 Unmap 上：此时 iova 已被摘走、busy +
     * pending_iova 仍占着那段 VA（页表还没拆完），任何重入 Map 都不该拿到同一区间。 */
    VOID Unmap(UINT64, BYTES) override
    {
        ++unmaps;
        if (Hook h = uhook) {
            uhook = nullptr;
            h(ucookie);
        }
    }
    VOID Reset() override {}

    Hook hook = nullptr;
    VOID *cookie = nullptr;
    Hook uhook = nullptr;
    VOID *ucookie = nullptr;
    UINT32 maps = 0;
    UINT32 unmaps = 0;
};

struct ConcurrentMapCtx {
    A650BoArena *arena;
    UINT64 handle;      /* 在 SMMU 回调里重入 Map 的那笔 BO */
    UINT64 iova;
    const VOID *owner;
    Result inner = Result::Argument;
    BOOL ran = false;
};

static VOID ConcurrentMapHook(VOID *cookie)
{
    ConcurrentMapCtx *ctx = static_cast<ConcurrentMapCtx *>(cookie);
    ctx->ran = true;
    ctx->inner = ctx->arena->Map(ctx->handle, ctx->iova, 1, 1, 3, ctx->owner);
}

static VOID A650BoArenaConcurrentMap()
{
    static int owner;   /* 同一个“连接实例”：真机上并发 BoMap 就发生在同一连接内 */
    const UINT64 va_a = A650BoArena::kBoWindowIova + 0x10000;
    const UINT64 va_b = A650BoArena::kBoWindowIova + 0x40000;   /* 与 va_a 不重叠 */
    ReentrantSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "concurrent-map arena ready");
    UINT64 a = 0, b = 0;
    Check(arena.SeedHostTestEntry(0x2000, &owner, &a) == Result::Ok, "seed BO A (8 KiB)");
    Check(arena.SeedHostTestEntry(0x1000, &owner, &b) == Result::Ok, "seed BO B (4 KiB)");
    Check(a && b && a != b, "seeded handles are distinct");

    /* (a) 兄弟 BO 正在 Map 到 va_a（busy，pending_iova = va_a）时，并发 Map 一段
     * **不重叠**的 va_b 必须成功 —— 旧代码在这里必拒（恒真判据）。 */
    ConcurrentMapCtx disjoint{&arena, b, va_b, &owner};
    smmu.hook = ConcurrentMapHook;
    smmu.cookie = &disjoint;
    Check(arena.Map(a, va_a, 1, 1, 3, &owner) == Result::Ok, "outer map to va_a succeeds");
    Check(disjoint.ran, "concurrent map ran inside the SMMU callback");
    Check(disjoint.inner == Result::Ok, "concurrent disjoint map is accepted (no false reject)");
    Check(smmu.maps == 2, "both maps reached the SMMU (inner one was not rejected early)");
    UINT64 got = 0;
    Check(arena.Lookup(a, &got, nullptr, &owner) == Result::Ok && got == va_a,
          "BO A is mapped at va_a");
    Check(arena.Lookup(b, &got, nullptr, &owner) == Result::Ok && got == va_b,
          "BO B is mapped at va_b");

    /* 回到“两张 BO 都未映射”的状态，重叠用例才走 pending_iova 分支（否则已提交的
     * iova 也会命中，测不到修复点）。 */
    Check(arena.Unmap(a, &owner) == Result::Ok, "unmap A");
    Check(arena.Unmap(b, &owner) == Result::Ok, "unmap B");
    Check(arena.Lookup(a, &got, nullptr, &owner) == Result::Ok && got == 0, "A is unmapped");

    /* (b) 同一个忙态窗口里，并发 Map 与 va_a 重叠的区间必须拒绝 —— 真重叠不能漏。 */
    ConcurrentMapCtx overlap{&arena, b, va_a + 0x1000, &owner};
    smmu.hook = ConcurrentMapHook;
    smmu.cookie = &overlap;
    Check(arena.Map(a, va_a, 1, 1, 3, &owner) == Result::Ok, "outer map to va_a retried");
    Check(overlap.ran, "overlapping concurrent map ran inside the SMMU callback");
    Check(overlap.inner == Result::Argument,
          "concurrent map overlapping the in-flight va_a is refused");
    Check(arena.Lookup(b, &got, nullptr, &owner) == Result::Ok && got == 0,
          "refused BO B stays unmapped");

    /* (c) 正在 Unmap 的那段区间也不能被并发 Map 抢走：Unmap 在锁内把 iova 摘走，
     * busy + pending_iova 继续占位，直到锁外 smmu_->Unmap 返回。旧实现这段窗口里
     * iova 已变成“空闲”，并发 Map 会把新 PTE 写进正在被拆的页表。 */
    ConcurrentMapCtx during_unmap{&arena, b, va_a, &owner};
    smmu.uhook = ConcurrentMapHook;
    smmu.ucookie = &during_unmap;
    Check(arena.Unmap(a, &owner) == Result::Ok, "unmap A runs to completion");
    Check(during_unmap.ran, "concurrent map ran inside the SMMU unmap callback");
    Check(during_unmap.inner == Result::Argument,
          "concurrent map of the range being unmapped is refused");
    Check(arena.Lookup(b, &got, nullptr, &owner) == Result::Ok && got == 0,
          "BO B is still unmapped after the refused remap");
    /* 拆除真的完成后占位要收尾：同一个 VA 现在可以映射成功。 */
    Check(arena.Map(b, va_a, 1, 1, 3, &owner) == Result::Ok,
          "the range is free again once the unmap has finished");

    /* 收尾：连接关闭回收路径也要跑一遍（host Free 只 Unmap + 清槽，不碰 IOKit）。 */
    Check(arena.ReleaseAllFor(&owner) == 2, "both BOs released for the owner");
    Check(arena.Live() == 0, "arena is empty after release");
}

/* ---- 组：物理段表构建（A650BoArena::BuildSpans）---------------------------
 * BuildSpans 是 WalkPages / ImportTask 的**唯一**段表构建入口，三条判据缺一条都会
 * 真机可见：
 *   ① 相邻物理页必须合并 —— 否则 8 MiB 的表面按 4 KiB 拆出 2048 段，把段表撑到
 *      上限甚至 MemoryFailed；
 *   ② pa 必须非 0、4 KiB 对齐 —— `getPhysicalSegment` 返回 0 表示这页还没 wire；
 *   ③ `pa + 4 KiB` 不得越过 paLimit（1 << output_bits = 1 << 36）—— 越界的 PTE
 *      根本写不进 SMMU 叶子，写进去只会是截断后的垃圾地址。 */
static VOID A650BoArenaBuildSpans()
{
    using Extent = A650BoArena::Extent;
    Extent out[8]{};
    UINT32 n = 0;
    const UINT64 paLimit = 1ull << A650BoArena::kOutputBits;   /* 1 << 36 */

    /* (a) 全连续：4 个相邻页必须合并成 1 段。 */
    const UINT64 contiguous[4] = {0x10000, 0x11000, 0x12000, 0x13000};
    n = 0;
    Check(A650BoArena::BuildSpans(contiguous, 4, paLimit, out, 8, &n) == Result::Ok,
          "BuildSpans: contiguous pages are accepted");
    Check(n == 1 && out[0].pa == 0x10000ull && out[0].bytes == 0x4000u,
          "BuildSpans: 4 contiguous pages merge into one 16 KiB span");

    /* (b) 交替（不连续）：每页各成一段，段数 == 页数，且段序保持原序。 */
    const UINT64 alternating[3] = {0x10000, 0x12000, 0x14000};
    n = 0;
    Check(A650BoArena::BuildSpans(alternating, 3, paLimit, out, 8, &n) == Result::Ok,
          "BuildSpans: alternating pages are accepted");
    Check(n == 3 && out[0].pa == 0x10000ull && out[1].pa == 0x12000ull &&
              out[2].pa == 0x14000ull,
          "BuildSpans: alternating pages split into N spans (order preserved)");
    Check(out[0].bytes == 0x1000u && out[1].bytes == 0x1000u && out[2].bytes == 0x1000u,
          "BuildSpans: every unmerged span is one 4 KiB page");

    /* (c) 段数超过 cap：明确 MemoryFailed（比 kMaxExtents 更碎就失败，不写爆段表）。 */
    n = 0;
    Check(A650BoArena::BuildSpans(alternating, 3, paLimit, out, 2, &n) == Result::MemoryFailed,
          "BuildSpans: more spans than the caller's cap fails with MemoryFailed");

    /* (d) 位宽边界：pa == 1 << 36 必须拒绝（末页尾端正好越界）。 */
    const UINT64 atLimit[1] = {paLimit};
    n = 0;
    Check(A650BoArena::BuildSpans(atLimit, 1, paLimit, out, 8, &n) == Result::Argument,
          "BuildSpans: pa == 1 << 36 is rejected (page tail crosses output_bits)");

    /* (e) 位宽边界内最后一页：pa == (1 << 36) - 4 KiB 必须接受。 */
    const UINT64 lastPage[1] = {paLimit - 0x1000};
    n = 0;
    Check(A650BoArena::BuildSpans(lastPage, 1, paLimit, out, 8, &n) == Result::Ok,
          "BuildSpans: pa == (1 << 36) - 4 KiB is accepted");
    Check(n == 1 && out[0].pa == paLimit - 0x1000 && out[0].bytes == 0x1000u,
          "BuildSpans: the top page becomes one 4 KiB span");

    /* (f) 其余拒绝口径：0 页 / 未 wire 的页(pa==0) / 非 4 KiB 对齐 / paLimit 太小。 */
    n = 7;
    Check(A650BoArena::BuildSpans(contiguous, 0, paLimit, out, 8, &n) == Result::Argument,
          "BuildSpans: zero pages is refused");
    const UINT64 unwired[2] = {0x10000, 0};
    Check(A650BoArena::BuildSpans(unwired, 2, paLimit, out, 8, &n) == Result::Argument,
          "BuildSpans: an unwired page (pa == 0) is refused");
    const UINT64 misaligned[1] = {0x10800};
    Check(A650BoArena::BuildSpans(misaligned, 1, paLimit, out, 8, &n) == Result::Argument,
          "BuildSpans: a non-4KiB-aligned pa is refused");
    Check(A650BoArena::BuildSpans(contiguous, 1, 0x1000, out, 8, &n) == Result::Argument,
          "BuildSpans: paLimit <= one page is refused");
    Check(A650BoArena::BuildSpans(nullptr, 1, paLimit, out, 8, &n) == Result::Argument,
          "BuildSpans: null page array is refused");
    /* (g) v111 计数模式：`out == nullptr` 只校验 + 数段数，不写段表。
     * WalkPages 靠它先算 runs 再按 runs 精确分配段表（不再固定按 kMaxExtents 预留）。 */
    n = 0;
    Check(A650BoArena::BuildSpans(contiguous, 1, paLimit, nullptr, 8, &n) == Result::Ok && n == 1,
          "BuildSpans: count-only mode (out == nullptr) reports the merged run count");
    n = 0;
    Check(A650BoArena::BuildSpans(alternating, 3, paLimit, nullptr, 8, &n) == Result::Ok && n == 3,
          "BuildSpans: count-only mode counts the alternating pages as 3 runs");
    n = 7;
    Check(A650BoArena::BuildSpans(alternating, 3, paLimit, nullptr, 2, &n) == Result::MemoryFailed,
          "BuildSpans: count-only mode still enforces the cap");
    n = 7;
    Check(A650BoArena::BuildSpans(unwired, 2, paLimit, nullptr, 8, &n) == Result::Argument,
          "BuildSpans: count-only mode still rejects an unwired page");
    Check(A650BoArena::BuildSpans(contiguous, 1, paLimit, nullptr, 0, &n) == Result::Argument,
          "BuildSpans: count-only mode still requires a non-zero cap");

    /* (h) v111 回归：段表上限必须覆盖**整个**单 BO 上限（kMaxBoShift = 28 → 65536 页）。
     * 旧 kMaxExtents = 2048 只够 8 MiB 全打散，真机上 backboardd 导入 0xfa0000
     * （1600×2560×4 = 16 MiB = 4000 页）全屏帧缓冲时报
     *   `4000 pages fragment into more than kMaxExtents=2048 runs` → 灰屏。 */
    Check(A650BoArena::kMaxExtents == (1u << (A650BoArena::kMaxBoShift - 12)),
          "kMaxExtents == one extent per 4 KiB page up to kMaxBoShift (256 MiB)");
    Check(A650BoArena::kMaxExtents >= 4000,
          "kMaxExtents covers the 4000-page full-screen framebuffer (0xfa0000)");

    /* 4000 个**全打散**的 4 KiB 页（相邻页之间隔一页，永不合并）：
     * 计数模式与写入模式必须都给出 runs == 4000 且 Ok。 */
    enum : UINT32 { kScatteredPages = 4000 };
    static UINT64 scattered[kScatteredPages];
    static Extent scattered_ext[kScatteredPages];
    for (UINT32 i = 0; i < (UINT32)kScatteredPages; i++) {
        scattered[i] = 0x100000ull + (UINT64)i * 0x2000ull;   /* 每页间隔 4 KiB ⇒ 不合并 */
    }
    UINT32 runs = 0;
    Check(A650BoArena::BuildSpans(scattered, (UINT32)kScatteredPages, paLimit, nullptr,
                                  A650BoArena::kMaxExtents, &runs) == Result::Ok &&
              runs == (UINT32)kScatteredPages,
          "BuildSpans: count-only mode reports 4000 runs for a fully fragmented 16 MiB BO");
    Check(A650BoArena::BuildSpans(scattered, (UINT32)kScatteredPages, paLimit, nullptr, 2048,
                                  &runs) == Result::MemoryFailed,
          "BuildSpans: the old 2048-extent cap still fails this BO (v110 grey-screen repro)");
    UINT32 written = 0;
    Check(A650BoArena::BuildSpans(scattered, (UINT32)kScatteredPages, paLimit, scattered_ext,
                                  (UINT32)kScatteredPages, &written) == Result::Ok &&
              written == (UINT32)kScatteredPages,
          "BuildSpans: 4000 fragmented pages are written into exactly 4000 extents");
    Check(scattered_ext[0].pa == 0x100000ull && scattered_ext[0].bytes == 0x1000u &&
              scattered_ext[kScatteredPages - 1].pa ==
                  scattered[kScatteredPages - 1] &&
              scattered_ext[kScatteredPages - 1].bytes == 0x1000u,
          "BuildSpans: fragmented spans keep page order and never merge");
}

/* ---- 组：映射租约契约（Lease / Unlease / Free）---------------------------
 * v110 用 `leases` 显式记账"用户 PTE 是否还指着这块内存"，取代了旧的
 * `md->getRetainCount() > 1` 猜测（Corpse 场景下旧门禁永远猜错）。
 * 这里钉住三条真机后果：
 *   ① 有租约时 Free 必须**立刻归还 iova**（fl27：Turnip 已经认为这段 VA 可重用，
 *      留着它会让下一个同地址 BoMap 被重叠检查拒成 BadArgument）；
 *   ② 同一笔 Free 必须把 `busy`/`pending_iova` 收干净 —— 否则下一次 Map 会被判成
 *      “并发 map 在途”，而 ReleaseAllFor 会永远跳过它（BO 永久泄漏）；
 *   ③ token 错了不许减别人的计数，计数到 0xFFFFFFFF 不许溢出。 */
static VOID A650BoArenaLeaseContract()
{
    static int owner;             /* “连接实例”身份 */
    static int fakeDescriptor;    /* host 只当 != nullptr 判据，不会被解引用 */
    ReentrantSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "lease arena ready");

    /* Lease 要求拥有 owning descriptor（真机是 IOBufferMemoryDescriptor）。 */
    UINT64 bare = 0;
    UINT32 tok = 0;
    Check(arena.SeedHostTestEntry(0x1000, &owner, &bare) == Result::Ok, "seed BO without descriptor");
    Check(arena.Lease(bare, &tok, &owner) == Result::Argument,
          "Lease refuses a BO without an owning descriptor");
    Check(arena.Free(bare, &owner) == Result::Ok, "descriptor-less seed can still be freed");
    Check(arena.Live() == 0, "arena is empty after the descriptor-less case");

    UINT64 h = 0;
    Check(arena.SeedHostTestEntry(0x4000, &owner, &h, &fakeDescriptor) == Result::Ok,
          "seed 16 KiB BO with an owning descriptor");
    UINT32 tok1 = 0, tok2 = 0;
    Check(arena.Lease(h, &tok1, &owner) == Result::Ok, "first BoCpuMap takes a lease");
    Check(arena.Lease(h, &tok2, &owner) == Result::Ok, "second BoCpuMap takes a lease");
    Check(tok1 && tok1 == tok2, "both leases return the same CPU-mapping token");

    const UINT64 va = A650BoArena::kBoWindowIova + 0x20000;
    Check(arena.Map(h, va, 1, 1, 3, &owner) == Result::Ok, "leased BO maps into the GPU window");
    UINT64 got = 0;
    Check(arena.Lookup(h, &got, nullptr, &owner) == Result::Ok && got == va,
          "leased BO reports its mapped iova");

    /* ★ 核心用例一：有租约的 Free 只交还 iova、保留内存（Busy）。 */
    Check(arena.Free(h, &owner) == Result::Busy,
          "Free with live leases is deferred (Busy)");
    Check(arena.Lookup(h, &got, nullptr, &owner) == Result::Ok && got == 0,
          "deferred Free clears the iova synchronously (fl27: VA is reusable)");
    Check(smmu.unmaps == 1, "deferred Free reaches the SMMU unmap path");
    Check(arena.Live() == 1, "deferred Free keeps the entry (pages pinned by leases)");

    /* ★ 核心用例二：deferred Free 必须清掉 busy/pending_iova。用同一段 VA 立刻
     * 重映射来判定：busy 还挂着时 Map 会被 "concurrent map in flight" 直接拒掉；
     * 而且不清 busy 的话 ReleaseAllFor 会永远跳过这笔 BO（真机泄漏形态）。 */
    const UINT32 mapsBefore = smmu.maps;
    Check(arena.Map(h, va, 1, 1, 3, &owner) == Result::Ok,
          "deferred Free clears busy (re-map of the same VA succeeds)");
    Check(smmu.maps == mapsBefore + 1, "the re-map really reached the SMMU");

    /* 错误 token 不许消耗别人的租约：紧接着两次正确 token 都必须成功。 */
    Check(arena.Unlease(h, tok1 + 1, &owner) == Result::Argument,
          "Unlease with a wrong token is refused");
    Check(arena.Unlease(h, tok1, &owner) == Result::Ok, "Unlease drops one lease");
    Check(arena.Unlease(h, tok2, &owner) == Result::Ok,
          "Unlease drops the last lease (the wrong-token call consumed nothing)");
    Check(arena.Unlease(h, tok1, &owner) == Result::Busy,
          "Unlease with no lease left is Busy");
    Check(arena.Free(h, &owner) == Result::Ok, "Free after leases are gone reclaims the BO");
    Check(arena.Live() == 0, "arena is empty after the lease contract");

    /* ★ 核心用例三：租约计数溢出保护（上游对应 kIOReturnNoResources）。 */
    UINT64 ceiling = 0;
    Check(arena.SeedHostTestEntry(0x1000, &owner, &ceiling, &fakeDescriptor, 0xFFFFFFFFu) ==
              Result::Ok,
          "seed a BO sitting at the lease ceiling");
    Check(arena.Lease(ceiling, &tok, &owner) == Result::MemoryFailed,
          "Lease refuses to overflow UINT32_MAX leases (MemoryFailed)");
    Check(arena.Lease(ceiling, &tok, &owner) == Result::MemoryFailed,
          "the overflow guard is stable across retries");
    /* 收尾：连接关闭路径负责把租约清零后回收（host 上 Free 只 Unmap + 清槽）。 */
    Check(arena.ReleaseAllFor(&owner, 58) == 1, "release-all reclaims the ceiling BO");
    Check(arena.Live() == 0, "arena is empty after the overflow case");
}

/* ---- 组：连接关闭回收（ReleaseAllFor）-----------------------------------
 * 真机关闭链是 waitPendingWork() → dropViews() → ReleaseAllFor()。ReleaseAllFor 的
 * 契约是**进循环前先把该 owner 名下的 leases 清零**：否则 fl27 的 never_unmap 形态
 * 会让每笔 BO 都回 Busy，关闭后内存永远收不回来（且连接已死，再没人能还租约）。 */
static VOID A650BoArenaReleaseAllFor()
{
    static int owner;
    static int other;
    static int fakeDescriptor;
    ReentrantSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "release-all arena ready");

    UINT64 leasedA = 0, leasedB = 0, plain = 0, foreign = 0;
    Check(arena.SeedHostTestEntry(0x1000, &owner, &leasedA, &fakeDescriptor, 2) == Result::Ok,
          "seed leased BO A (2 leases)");
    Check(arena.SeedHostTestEntry(0x1000, &owner, &leasedB, &fakeDescriptor, 1) == Result::Ok,
          "seed leased BO B (1 lease)");
    Check(arena.SeedHostTestEntry(0x2000, &owner, &plain) == Result::Ok, "seed unleleased BO C");
    Check(arena.SeedHostTestEntry(0x1000, &other, &foreign, &fakeDescriptor, 1) == Result::Ok,
          "seed another connection's leased BO");
    Check(arena.Live() == 4, "four BOs are live");

    /* 单笔 Free 面对租约只会延后 —— 这就是 ReleaseAllFor 必须先清零租约的原因。 */
    Check(arena.Free(leasedA, &owner) == Result::Busy,
          "a leased BO cannot be freed directly (Busy)");
    Check(arena.ReleaseAllFor(&owner, 58) == 3,
          "ReleaseAllFor clears leases and frees all owned BOs (mixed leased/unleased)");
    Check(arena.Live() == 1, "only the other connection's BO survives");
    Check(arena.ReleaseAllFor(&owner, 58) == 0,
          "the second ReleaseAllFor (clientClose then free) is a no-op");
    Check(arena.ReleaseAllFor(&other, 58) == 1,
          "the other connection's BO is released on its own close");
    Check(arena.Live() == 0, "arena is empty after both connections closed");
}

/* ---- 组：O(1) SlotLocked 的边界与代际校验 -------------------------------
 * handle 是客户端给的 u64，旧实现 `HandleSlot(handle)` 对任意值都能算出一个下标，
 * 0xFFFFFFFF 直接越界（GAP-01）。现在只做一次寻址：low ∈ (0, kMaxBo] 时才取
 * `entries_[low - 1]`，再用**整 64 位**比较确认 generation。这里把已知的越界/伪造
 * 形态全部走一遍公开入口，任何一个走到下标计算就是内存破坏。 */
static VOID A650BoArenaSlotBounds()
{
    static int owner;
    ReentrantSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "slot-bounds arena ready");

    const UINT64 bad[] = {
        0ull,                                                            /* 空句柄 */
        0xFFFFFFFFull,                                                   /* low 全 1 */
        (UINT64)(A650BoArena::kMaxBo + 1),                               /* low 刚过上限 */
        (1ull << 32) | (UINT64)(A650BoArena::kMaxBo + 1),                /* 过上限 + generation */
        0xFFFFFFFF00000000ull | (UINT64)(A650BoArena::kMaxBo + 1),       /* 同上，高位也满 */
        (0xFFFFFFFFull << 32) | 1ull,                                    /* 合法低位 + 伪造 generation */
        0xFFFFFFFFFFFFFFFFull,                                           /* 全 1 */
    };
    for (UINT32 i = 0; i < (UINT32)(sizeof bad / sizeof bad[0]); ++i) {
        const UINT64 h = bad[i];
        UINT64 iova_out = 0xdeadbeefull;
        BYTES bytes_out = 0xdeadbeefull;
        Check(arena.Free(h) == Result::Argument, "Free on an out-of-range handle is refused");
        Check(arena.Free(h, &owner) == Result::Argument,
              "Free(owner) on an out-of-range handle is refused");
        Check(arena.Lookup(h, &iova_out, &bytes_out) == Result::Argument,
              "Lookup on an out-of-range handle is refused");
        Check(arena.Unmap(h) == Result::Argument, "Unmap on an out-of-range handle is refused");
        Check(arena.Map(h, A650BoArena::kBoWindowIova, 1, 1, 3) == Result::Argument,
              "Map on an out-of-range handle is refused");
        Check(arena.HandleForToken((UINT32)h, &iova_out) == Result::Argument,
              "HandleForToken on an out-of-range token is refused");
    }
    Check(arena.Live() == 0, "out-of-range handles never register an entry");

    /* 代际校验：槽位复用后旧句柄必须永久失效（否则旧客户端能操作新 BO）。 */
    UINT64 h1 = 0, h2 = 0;
    Check(arena.SeedHostTestEntry(0x1000, &owner, &h1) == Result::Ok, "seed slot 0");
    Check((h1 & 0xFFFFFFFFull) == 1ull, "the first handle encodes slot 0 as low = 1");
    Check(arena.Free(h1, &owner) == Result::Ok, "free the first handle");
    Check(arena.Free(h1, &owner) == Result::Argument,
          "the old handle is dead once its slot was freed");
    Check(arena.SeedHostTestEntry(0x1000, &owner, &h2) == Result::Ok, "re-seed slot 0");
    Check((h2 & 0xFFFFFFFFull) == 1ull, "the re-seeded BO reuses slot 0");
    Check(h2 != h1, "a reused slot always gets a new generation");
    Check(arena.Free(h1, &owner) == Result::Argument,
          "a stale-generation handle is refused even though its slot is live");
    Check(arena.Free(h2, &owner) == Result::Ok, "the fresh handle still works");
    Check(arena.Live() == 0, "arena is empty after the generation checks");
}

/* ---- 组：容量常量契约 ---------------------------------------------------
 * kMaxBo 同时被两条硬约束夹住：
 *   ① token = slot + 1 会当作 clientMemoryForType 的 type 用，绝不能撞上隧道
 *      mailbox 的 0xC0DE；
 *   ② 槽位要能被 handle 的低 32 位 O(1) 反查（SlotLocked），上限之外的句柄一律拒绝。
 * 1024 → 2048 是因为多客户端（backboardd/SpringBoard/Poster/Wallpaper）同时持几百
 * 笔 BO 时 1024 会耗尽、Alloc 只能失败。SMMU 那边 kL3Slots 必须装得下 13 个插件槽
 * 的 VA 总量（1024 张 2 MiB 表 + 内核/自检低地址区余量）。 */
static VOID A650ArenaCapacityContract()
{
    Check(A650BoArena::kMaxBo == 2048, "the BO arena holds 2048 slots");
    Check(A650BoArena::kMaxBo < 0xC0DE,
          "the BO slot count stays below the tunnel mailbox type 0xC0DE");
    Check(A650SmmuPageTable::kL3Slots == 1056,
          "the SMMU L3 pool covers the 13 plugin slots (1056 tables)");
}

/* 6) A650BoArena 跨 VM 同 VA 放行 + 同 VM 重叠仍拒。 */
static VOID A650BoArenaPerVmIsolation()
{
    Phase2SmmuRig rig;
    A650BoArena arena;
    Check(arena.Init(&rig.smmu) == Result::Ok, "arena vm: init against a live SMMU");

    UINT32 vmA = 0, vmB = 0;
    Check(rig.smmu.CreateVm(51, "A", &vmA) == Result::Ok, "arena vm: vm A created");
    Check(rig.smmu.CreateVm(52, "B", &vmB) == Result::Ok, "arena vm: vm B created");

    static const UINT8 ownerA_storage = 0x11u;
    static const UINT8 ownerB_storage = 0x22u;
    const VOID *const ownerA = &ownerA_storage;
    const VOID *const ownerB = &ownerB_storage;
    UINT64 hA = 0, hB = 0;
    Check(arena.SeedHostTestEntry(0x10000, ownerA, &hA) == Result::Ok,
          "arena vm: BO A registered");
    Check(arena.SeedHostTestEntry(0x10000, ownerB, &hB) == Result::Ok,
          "arena vm: BO B registered");

    const UINT64 win = 0x80000000ull;
    const BYTES  winBytes = 0x80000000ull;
    Check(arena.Map(hA, win, 3u, 0u, 2u, ownerA, win, winBytes, vmA) == Result::Ok,
          "arena vm: VM A maps 64 KiB at 0x80000000");
    Check(arena.Map(hB, win, 3u, 0u, 2u, ownerB, win, winBytes, vmB) == Result::Ok,
          "arena vm: VM B maps the SAME VA at 0x80000000 (cross-VM is allowed)");

    UINT64 leafA = 0, leafB = 0;
    Check(rig.smmu.DescribeVm(vmA, win, &leafA) == Result::Ok && leafA != 0ull,
          "arena vm: VM A's mapping is in VM A's page table");
    Check(rig.smmu.DescribeVm(vmB, win, &leafB) == Result::Ok && leafB != 0ull,
          "arena vm: VM B's mapping is in VM B's page table");

    /* 同一 VM 内的重叠仍然必须拒绝（fl27 / C6 回归用例）。用**另一笔** BO 去撞：
     * 若用已经映射过的 hA，拒绝理由会退化成"already mapped"，测不到重叠判据。 */
    UINT64 hA2 = 0;
    Check(arena.SeedHostTestEntry(0x10000, ownerA, &hA2) == Result::Ok,
          "arena vm: a second BO for the same owner registered");
    Check(arena.Map(hA2, win + 0x8000ull, 3u, 0u, 2u, ownerA, win, winBytes, vmA) == Result::Argument,
          "arena vm: an overlapping map inside the same VM is still refused");
    Check(arena.Map(hA2, win + 0x10000ull, 3u, 0u, 2u, ownerA, win, winBytes, vmA) == Result::Ok,
          "arena vm: a non-overlapping map right after BO A is accepted");

    /* ReleaseAllFor(ownerA) 用 UnmapVm(vmA) 拆表：B 的映射必须毫发无损。 */
    Check(arena.ReleaseAllFor(ownerA, 0) == 2u, "arena vm: both of owner A's BOs released");
    UINT64 leafA2 = 0, leafB2 = 0;
    Check(rig.smmu.DescribeVm(vmA, win, &leafA2) == Result::Ok && leafA2 == 0ull,
          "arena vm: VM A's mapping is gone after ReleaseAllFor(A)");
    Check(rig.smmu.DescribeVm(vmB, win, &leafB2) == Result::Ok && leafB2 == leafB,
          "arena vm: VM B's mapping is untouched by A's teardown");
    Check(arena.ReleaseAllFor(ownerB, 0) == 1u, "arena vm: owner B's BO released");

    rig.smmu.DestroyVm(vmA);
    rig.smmu.DestroyVm(vmB);
    Check(rig.smmu.LiveProcVmCount() == 0u, "arena vm: all VMs destroyed");
}

/* 14) A650BoArena::LookupMany（v115：锁内区间 + 地址空间校验）与 care_ 索引。
 *     旧签名要求调用方把 BO 基址/BO 长度/vm_id 三个数组带回内核栈（2.5 KiB），
 *     新签名只需要 vas/lens；语义必须一点不松。 */
static VOID A650BoArenaLookupMany()
{
    MockSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "lookupmany: arena ready");
    static const UINT8 ownerTag = 0x5a;
    static const UINT8 otherTag = 0x5b;
    const VOID *const owner = &ownerTag;
    const VOID *const other = &otherTag;

    UINT64 h[3] = {0, 0, 0};
    Check(arena.SeedHostTestEntry(0x4000, owner, &h[0]) == Result::Ok, "lookupmany: BO 0 seeded");
    Check(arena.SeedHostTestEntry(0x4000, owner, &h[1]) == Result::Ok, "lookupmany: BO 1 seeded");
    Check(arena.SeedHostTestEntry(0x2000, owner, &h[2]) == Result::Ok, "lookupmany: BO 2 seeded");

    abi::SubmitBuffer req[3] = {};
    req[0].handle = h[0];
    req[0].iova = 0x1000ull;
    req[0].bytes = 0x1000ull;
    req[1].handle = h[1];
    req[1].iova = 0x0ull;
    req[1].bytes = 0x2000ull;
    req[2].handle = h[2];
    req[2].iova = 0x1000ull;
    req[2].bytes = 0x1000ull;

    UINT64 iovas[3] = {};
    UINT32 lens[3] = {};
    Check(arena.LookupMany(req, 3u, owner, kKernelVm, iovas, lens) == Result::Ok,
          "lookupmany: a batch of three resolves in one lock");
    Check(iovas[0] == 0x1000ull && lens[0] == 0x1000u,
          "lookupmany: out_iovas is the requested block start, not the BO base");
    Check(iovas[1] == 0x0ull && lens[1] == 0x2000u, "lookupmany: a zero-offset IB is legal");
    Check(iovas[2] == 0x1000ull && lens[2] == 0x1000u, "lookupmany: the last entry is filled in order");

    /* ---- 拒绝面：任何一条不满足都必须整批 Argument ---- */
    abi::SubmitBuffer bad = req[0];
    bad.handle = 0xdead0001ull;
    Check(arena.LookupMany(&bad, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: an unknown handle rejects the batch");
    Check(arena.LookupMany(req, 1u, other, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: a foreign owner rejects the batch");
    Check(arena.LookupMany(req, 1u, owner, kFirstProcVm, iovas, lens) == Result::Argument,
          "lookupmany: a BO from another address space rejects the batch");

    bad = req[0];
    bad.bytes = 0x4000ull;    /* 0x1000 + 0x4000 > BO 的 0x4000 */
    Check(arena.LookupMany(&bad, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: an IB running past the end of its BO is refused");
    bad = req[0];
    bad.iova = 0x4000ull;
    bad.bytes = 0x1000ull;    /* 起点正好在 BO 末尾 */
    Check(arena.LookupMany(&bad, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: an IB starting at the BO end is refused");
    bad = req[0];
    bad.bytes = 0u;
    Check(arena.LookupMany(&bad, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: a zero-length IB is refused");
    bad = req[0];
    bad.bytes = 0x2ull;
    Check(arena.LookupMany(&bad, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: a non-dword-aligned IB is refused");
    Check(arena.LookupMany(req, 0u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: an empty batch is refused");
    Check(arena.LookupMany(nullptr, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: a null buffer array is refused");

    /* 整批拒绝：第 3 条坏的，前两条不能"半通过"被提交。 */
    abi::SubmitBuffer mixed[3] = {req[0], req[1], req[2]};
    mixed[2].handle = 0xdead0002ull;
    Check(arena.LookupMany(mixed, 3u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: one bad entry rejects the whole batch");

    /* ---- 真实映射后的 BO：IB 区间以 BO 基址为原点 ---- */
    const UINT64 base = A650BoArena::kBoWindowIova + 0x10000ull;
    Check(arena.Map(h[0], base, 1u, 1u, 3u, owner) == Result::Ok, "lookupmany: BO 0 mapped");
    abi::SubmitBuffer mapped = req[0];
    mapped.iova = base + 0x800ull;
    mapped.bytes = 0x800ull;
    Check(arena.LookupMany(&mapped, 1u, owner, kKernelVm, iovas, lens) == Result::Ok &&
              iovas[0] == base + 0x800ull && lens[0] == 0x800u,
          "lookupmany: an in-BO suballocation resolves to base + offset");
    mapped.iova = base - 0x1000ull;
    Check(arena.LookupMany(&mapped, 1u, owner, kKernelVm, iovas, lens) == Result::Argument,
          "lookupmany: an IB starting before the BO is refused");
    Check(arena.Unmap(h[0], owner) == Result::Ok, "lookupmany: BO 0 unmapped");

    /* ---- care_ 索引：登记 / 去重 / swap-remove / Free 摘除 ----
     * host 没有 BoImport，needs_cache_maint 恒 false，真实登记点不可达；这四条不变式
     * 通过 host 专用入口直接驱动（纯元数据）。 */
    Check(arena.CareCountForTest() == 0u, "care: the index starts empty");
    arena.CareSeedForTest(h[0], true);
    Check(arena.CareCountForTest() == 1u && arena.CareHasHandleForTest(h[0]),
          "care: a mapped BO is registered");
    arena.CareSeedForTest(h[0], true);
    Check(arena.CareCountForTest() == 1u, "care: re-registering the same slot is a no-op");
    arena.CareSeedForTest(h[1], true);
    Check(arena.CareCountForTest() == 2u, "care: a second BO is appended");
    arena.CareSeedForTest(h[0], false);
    Check(arena.CareCountForTest() == 1u && !arena.CareHasHandleForTest(h[0]) &&
              arena.CareHasHandleForTest(h[1]),
          "care: swap-remove drops only the requested slot");
    arena.CareSeedForTest(h[0], false);
    Check(arena.CareCountForTest() == 1u, "care: removing an absent slot is a no-op");
    Check(arena.Free(h[1]) == Result::Ok, "care: freeing a registered BO succeeds");
    Check(arena.CareCountForTest() == 0u, "care: Free() removes the slot from the index");
}

/* ---- v115b：`maint_pins` 的排他契约（Free / Unmap 必须 Busy）---------------
 * v115 真机 t=197.19s 的 panic：
 *   `panic: IOGMD: not wired for the IODMACommand @IOMemoryDescriptor.cpp:3252`
 * 根因：AcquireImportedWritesFor 在锁外还握着“段表 + prepare() 钉住的物理页”，
 * 而并发 BoFree 只做了 `md->retain()`（保对象、**不保钉页计数**）就把它 complete()
 * 了，锁外一调 getPhysicalSegment 就 panic。
 * 修法把这份引用显式化成 `Entry::maint_pins`：>0 时 Free / Unmap 一律 Busy，
 * **不摘槽、不 FreeExtents、不 complete()**，于是锁外那段读到的段表一定有效。
 * host 没有 IOKit（needs_cache_maint 恒 false、care 的真实登记点不可达），
 * 所以这里用 host 专用注入面直接钉住这条排他判据。 */
static VOID A650BoArenaMaintPins()
{
    static int owner;
    ReentrantSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "maintpins arena ready");

    UINT64 h = 0;
    Check(arena.SeedHostTestEntry(0x4000, &owner, &h) == Result::Ok, "maintpins: seed a BO");
    const UINT64 va = A650BoArena::kBoWindowIova + 0x30000;
    Check(arena.Map(h, va, 1, 1, 3, &owner) == Result::Ok, "maintpins: the BO is mapped");
    Check(arena.MaintPinsForTest(h) == 0u,
          "maintpins: a fresh entry carries no maintenance loan");
    Check(arena.MaintPinSeedForTest(0xdeadbeefull, 1) == Result::Argument,
          "maintpins: seeding an unknown handle is refused");

    /* ★ 核心用例：maint_pins > 0 = cache 维护正在锁外引用段表与已钉页。 */
    Check(arena.MaintPinSeedForTest(h, 1) == Result::Ok, "maintpins: take a maintenance loan");
    UINT64 got = 0;
    Check(arena.Free(h, &owner) == Result::Busy,
          "maintpins: Free during cache maintenance is refused (Busy)");
    Check(arena.Live() == 1u, "maintpins: the refused Free keeps the entry alive");
    Check(arena.Lookup(h, &got, nullptr, &owner) == Result::Ok && got == va,
          "maintpins: the refused Free leaves the mapping untouched");
    Check(smmu.unmaps == 0u, "maintpins: the refused Free never reaches the SMMU");

    Check(arena.Unmap(h, &owner) == Result::Busy,
          "maintpins: Unmap during cache maintenance is refused (Busy)");
    Check(arena.Lookup(h, &got, nullptr, &owner) == Result::Ok && got == va,
          "maintpins: the refused Unmap keeps the iova (no half-torn mapping)");
    Check(smmu.unmaps == 0u, "maintpins: the refused Unmap never reaches the SMMU");
    Check(arena.MaintPinsForTest(h) == 1u,
          "maintpins: both refusals leave the loan count intact");

    /* ★ 归还租借后一切恢复正常：Unmap → Free 都成功。 */
    Check(arena.MaintPinSeedForTest(h, 0) == Result::Ok, "maintpins: return the loan");
    Check(arena.Unmap(h, &owner) == Result::Ok,
          "maintpins: Unmap succeeds after the loan is returned");
    Check(smmu.unmaps == 1u, "maintpins: the accepted Unmap reaches the SMMU");
    Check(arena.Free(h, &owner) == Result::Ok,
          "maintpins: Free succeeds after the loan is returned");
    Check(arena.Live() == 0u, "maintpins: the arena is empty");

    /* 槽位复用必须从 0 起算：否则新 BO 会继承上一笔的租借，永久 Free 不掉。 */
    UINT64 again = 0;
    Check(arena.SeedHostTestEntry(0x1000, &owner, &again) == Result::Ok,
          "maintpins: re-seed the recycled slot");
    Check(arena.MaintPinsForTest(again) == 0u, "maintpins: InsertEntry zeroes the loan count");
    Check(arena.Free(again, &owner) == Result::Ok, "maintpins: the recycled BO frees cleanly");
}

/* 7) 方法 19（SubmitManifest）的 arena 侧语义：子区间定向维护 + cpu_tag Seed-Skip +
 *    方法 20 的代际。这是 v116 根治 120 fps CacheMaint 的入口，host 构建跑完整决策
 *    （只有最后的 dc civac 是空操作），所以 skip/flush 计数就是真机上的命中集合。 */
static VOID A650BoArenaScopedManifest()
{
    /* v118：本用例逐条钉住的是**v117 的回退语义** —— acquire 无条件清零 seed 标签、
     * GPU 要写的条目永不 Seed-Skip。v118 默认（`dagu-gpu-keep-clean-tag=1`）把这两条
     * 都放开了，所以这里显式关掉开关，让下面每一条断言仍然精确对应 v117 行为；
     * 默认路径由 A650BoArenaScopedKeepCleanTag() 覆盖（同一批数字的另一半）。 */
    KeepCleanTagSetForTest(0);
    Check(abi::kMethodSubmitManifest == 19u && abi::kMethodGetSurfaceGen == 20u,
          "v116 manifest: method numbers match the official ABI (19/20)");
    Check(sizeof(abi::SubmitAccess) == 24u && sizeof(abi::SubmitManifest) == 4080u,
          "v116 manifest: the access record is 24 B and the manifest record is 4080 B");
    Check(((abi::kAccessFlagRead >> 30) & 3u) == 1u &&
              ((abi::kAccessFlagWrite >> 30) & 3u) == 2u &&
              (((abi::kAccessFlagRead | abi::kAccessFlagWrite) >> 30) & 3u) == 3u,
          "v116 manifest: pages_and_flags[31:30] maps to (READ, WRITE) = (bit0, bit1)");
    Check(abi::kManifestFlagKnownMask == 0x0000ff07u &&
              (abi::kManifestFlagComplete & ~abi::kManifestFlagKnownMask) == 0u,
          "v116 manifest: unknown flag bits are rejected by the known mask");

    MockSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "v116 manifest: arena init");
    static const UINT8 owner_storage = 0x7Au;
    static const UINT8 other_storage = 0x7Bu;
    const VOID *const owner = &owner_storage;
    const VOID *const other = &other_storage;

    UINT64 hA = 0, hB = 0;
    Check(arena.ScopedSeedForTest(0x10000u, owner, 0x40000000ull, &hA) == Result::Ok,
          "v116 manifest: imported BO A seeded (16 pages)");
    Check(arena.ScopedSeedForTest(0x10000u, owner, 0x50000000ull, &hB) == Result::Ok,
          "v116 manifest: imported BO B seeded (16 pages)");
    Check(arena.Map(hA, 0x70001000ull, 3u, 0u, 2u, owner) == Result::Ok,
          "v116 manifest: A maps as a non-coherent writable import (needs cache maint)");
    Check(arena.Map(hB, 0x70020000ull, 3u, 0u, 2u, owner) == Result::Ok,
          "v116 manifest: B maps as well");
    Check(arena.CareCountForTest() == 2u, "v116 manifest: both imports enter the care index");

    UINT64 flushes = 0, skips = 0;
    arena.CacheMaintStats(&flushes, &skips);
    const UINT64 f0 = flushes, s0 = skips;

    /* ① 只报 A 的 [1,3) 页、READ、tag=0xAA：A 刷一次；没被 manifest 点名的 B 跳过。 */
    ScopedAccess pubA[1] = {{hA, 1u, 2u, 1u, 0xAAull}};
    arena.PublishImportedScoped(owner, pubA, 1u, true, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f0 + 1ull, "v116 manifest: the submitted sub-range is flushed once");
    Check(skips == s0 + 1ull, "v116 manifest: the untouched BO is skipped (not fully flushed)");

    /* ② 同 tag、同区间、GPU 不写 ⇒ Seed-Skip（A 也跳过）。 */
    arena.PublishImportedScoped(owner, pubA, 1u, true, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f0 + 1ull, "v116 manifest: an unchanged cpu_tag does not flush again");
    Check(skips == s0 + 3ull, "v116 manifest: the Seed-Skip counts A and B as skips");

    /* ③ GPU 这次要**写**同一区间 ⇒ 绝不能跳（CPU 脏行必须先落到 DRAM）。 */
    ScopedAccess pubW[1] = {{hA, 1u, 2u, 3u, 0xAAull}};
    arena.PublishImportedScoped(owner, pubW, 1u, true, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f0 + 2ull, "v116 manifest: a GPU-write access is never seed-skipped");
    Check(skips == s0 + 4ull, "v116 manifest: B is still skipped");

    /* ④ tag 变了 ⇒ 必须重刷（这是"CPU 改过这批字节"的唯一信号）。 */
    ScopedAccess pubB[1] = {{hA, 1u, 2u, 1u, 0xBBull}};
    arena.PublishImportedScoped(owner, pubB, 1u, true, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f0 + 3ull, "v116 manifest: a new cpu_tag forces a flush");

    /* ⑤ 客户端宣告没有 tag（has_cpu_tags=0）⇒ 保守路径：照刷，并清掉历史。 */
    arena.PublishImportedScoped(owner, pubB, 1u, true, false);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f0 + 4ull, "v116 manifest: without cpu tags the range is always flushed");
    arena.PublishImportedScoped(owner, pubB, 1u, true, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f0 + 5ull,
          "v116 manifest: a no-tag pass invalidates the seed history (no false skip afterwards)");

    /* ⑥ 不完整 manifest / 没有清单 ⇒ 退回 v115b 全量路径（host 是空操作），
     *    绝不能把它当成"什么都没脏"而跳过。 */
    const UINT64 f1 = flushes, s1 = skips;
    arena.PublishImportedScoped(owner, nullptr, 0u, false, false);
    arena.PublishImportedScoped(owner, pubA, 1u, false, false);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f1 && skips == s1,
          "v116 manifest: incomplete/absent manifests take the full fallback (not the scoped path)");

    /* ⑦ 方法 20：只有 GPU WRITE 的退休才会推进表面代际。 */
    UINT64 genA = 99, genB = 99, genOther = 99;
    Check(arena.SurfaceGen(owner, hA, &genA) == Result::Ok && genA == 0ull,
          "v116 manifest: a fresh surface starts at generation 0");
    Check(arena.SurfaceGen(owner, hB, &genB) == Result::Ok && genB == 0ull,
          "v116 manifest: B's generation is independent");
    ScopedAccess acqA[1] = {{hA, 0u, 16u, 2u, 0ull}};
    arena.AcquireImportedScoped(owner, acqA, 1u, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f1 + 1ull, "v116 manifest: a GPU-write retire flushes its BO");
    Check(skips == s1 + 1ull, "v116 manifest: the pure-READ BO is skipped on retire");
    Check(arena.SurfaceGen(owner, hA, &genA) == Result::Ok && genA == 1ull,
          "v116 manifest: the generation advances exactly once per retire pass");
    Check(arena.SurfaceGen(owner, hB, &genB) == Result::Ok && genB == 0ull,
          "v116 manifest: only the written surface's generation moves");
    Check(arena.SurfaceGen(other, hA, &genOther) == Result::Ok && genOther == 0ull,
          "v116 manifest: another owner cannot read our surface generation");

    /* ⑧ 纯 READ 的退休不刷、不推进代际（这正是缓存省下来的另一半）。 */
    ScopedAccess acqR[1] = {{hA, 0u, 16u, 1u, 0ull}};
    const UINT64 f2 = flushes;
    arena.AcquireImportedScoped(owner, acqR, 1u, true);
    arena.CacheMaintStats(&flushes, &skips);
    Check(flushes == f2, "v116 manifest: a READ-only retire flushes nothing");
    Check(arena.SurfaceGen(owner, hA, &genA) == Result::Ok && genA == 1ull,
          "v116 manifest: a READ-only retire does not bump the generation");

    /* 收尾：释放两条导入 BO（host 只清元数据）。 */
    Check(arena.Unmap(hA, owner) == Result::Ok && arena.Free(hA, owner) == Result::Ok,
          "v116 manifest: A unmaps and frees cleanly");
    Check(arena.Unmap(hB, owner) == Result::Ok && arena.Free(hB, owner) == Result::Ok,
          "v116 manifest: B unmaps and frees cleanly");
    Check(arena.CareCountForTest() == 0u, "v116 manifest: the care index is empty again");
}

/* 8) v118：`dagu-gpu-keep-clean-tag`（默认 1）—— Seed-Skip 的两处放开。
 *
 *   ① AcquireImportedScoped 做完 `dc civac` 之后**保留** last_cleaned_cpu_tag 并把
 *      刷过的区间并进"已清理"覆盖范围（v117 无条件清零，导致下一帧同一个、根本没变
 *      的 cpu_tag 也命中不了 Seed-Skip）；
 *   ② PublishImportedScoped 允许 GPU 写的条目命中 Seed-Skip（覆盖区间已被
 *      clean+invalidate ⇒ 不可能再有脏行被逐出回 DRAM 踩坏 GPU 结果）。
 *
 * 每一条都配一条反向断言：tag 变了、tag == 0（未跟踪）、区间没被覆盖、开关 = 0 时
 * 都必须照刷。**红线**：cpu_tag == 0 永远是"必须刷"，它同时表示"未跟踪"和"多条
 * tag 冲突"，绝不能当成"CPU 没写过"。 */
static VOID A650BoArenaScopedKeepCleanTag()
{
    KeepCleanTagSetForTest(1);
    MockSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "v118 keep-tag: arena init");
    static const UINT8 owner_storage = 0x7Eu;
    const VOID *const owner = &owner_storage;

    UINT64 hA = 0;
    Check(arena.ScopedSeedForTest(0x10000u, owner, 0x40000000ull, &hA) == Result::Ok,
          "v118 keep-tag: imported BO A seeded (16 pages)");
    Check(arena.Map(hA, 0x70001000ull, 3u, 0u, 2u, owner) == Result::Ok,
          "v118 keep-tag: A maps as a non-coherent writable import");

    UINT64 flushes = 0, skips = 0;
    arena.CacheMaintStats(&flushes, &skips);
    UINT64 f = flushes, s = skips;
    /* 每一步只断言**增量**，失败时立刻把期望对齐到实测，避免一条错断言把后面所有
     * 步骤都染成红的（诊断价值在于"哪一步开始错的"）。 */
    auto Expect = [&](UINT64 df, UINT64 ds, const CHAR8 *what) {
        arena.CacheMaintStats(&flushes, &skips);
        const BOOL ok = (flushes == f + df) && (skips == s + ds);
        Check(ok, what);
        if (!ok) {
            f = flushes;
            s = skips;
        } else {
            f += df;
            s += ds;
        }
    };

    /* ① 首次 READ：CPU 脏行必须刷到 DRAM。 */
    ScopedAccess pub_r[1] = {{hA, 1u, 2u, 1u, 0xAAull}};
    arena.PublishImportedScoped(owner, pub_r, 1u, true, true);
    Expect(1u, 0u, "v118 keep-tag: the first publish of a dirty range flushes once");

    /* ② 同 tag、同区间、GPU 只读 ⇒ Seed-Skip（v116 已有行为，不许回退）。 */
    arena.PublishImportedScoped(owner, pub_r, 1u, true, true);
    Expect(0u, 1u, "v118 keep-tag: an unchanged cpu_tag range is seed-skipped (unchanged)");

    /* ③ ★ v118：同 tag、同区间、GPU 这次**要写** ⇒ 也跳过。
     * 覆盖区间已经 clean+invalidate，cache 里没有脏行可被逐出覆盖 GPU 结果。 */
    ScopedAccess pub_w[1] = {{hA, 1u, 2u, 3u, 0xAAull}};
    arena.PublishImportedScoped(owner, pub_w, 1u, true, true);
    Expect(0u, 1u, "v118 keep-tag: a GPU-write over an already-cleaned range is skipped");

    /* 反向 1：区间没被覆盖 ⇒ 必须刷（不能因为 tag 相同就跳过）。 */
    ScopedAccess pub_far[1] = {{hA, 4u, 2u, 1u, 0xAAull}};
    arena.PublishImportedScoped(owner, pub_far, 1u, true, true);
    Expect(1u, 0u, "v118 keep-tag: a range outside the cleaned window always flushes");

    /* ④ GPU 写退休：这一段必须刷（让 CPU 看见 GPU 结果），代际 +1。 */
    UINT64 gen = 99;
    ScopedAccess acq_w[1] = {{hA, 0u, 16u, 2u, 0ull}};
    arena.AcquireImportedScoped(owner, acq_w, 1u, true);
    Expect(1u, 0u, "v118 keep-tag: a GPU-write retire flushes (CPU must see the pixels)");
    Check(arena.SurfaceGen(owner, hA, &gen) == Result::Ok && gen == 1ull,
          "v118 keep-tag: the retire still advances the surface generation");

    /* ⑤ ★ v118 的核心：acquire 之后同一个 tag 再来，Publish **不再**重刷。
     * v117 在这里清零 last_cleaned_cpu_tag ⇒ 每帧 1 个 BO × ~1.25 ms 白刷。 */
    ScopedAccess pub_all[1] = {{hA, 0u, 16u, 1u, 0xAAull}};
    arena.PublishImportedScoped(owner, pub_all, 1u, true, true);
    Expect(0u, 1u, "v118 keep-tag: the publish after a retire is seed-skipped (the 1.25 ms fix)");
    /* 同一区间再以 GPU 写提交：同样跳过（③ 的"跨 retire"版本）。 */
    ScopedAccess pub_all_w[1] = {{hA, 0u, 16u, 3u, 0xAAull}};
    arena.PublishImportedScoped(owner, pub_all_w, 1u, true, true);
    Expect(0u, 1u, "v118 keep-tag: a GPU-write publish after a retire is skipped too");

    /* 反向 2：tag 变了 = CPU 改过这批字节 ⇒ 必须刷。 */
    ScopedAccess pub_tag[1] = {{hA, 0u, 16u, 1u, 0xBBull}};
    arena.PublishImportedScoped(owner, pub_tag, 1u, true, true);
    Expect(1u, 0u, "v118 keep-tag: a new cpu_tag always flushes");

    /* 反向 3（红线）：cpu_tag == 0 = 未跟踪/多条冲突 ⇒ 永远必须刷，且历史作废。 */
    ScopedAccess pub_zero[1] = {{hA, 0u, 16u, 1u, 0ull}};
    arena.PublishImportedScoped(owner, pub_zero, 1u, true, true);
    Expect(1u, 0u, "v118 keep-tag: cpu_tag == 0 is never skipped (untracked is not clean)");
    arena.PublishImportedScoped(owner, pub_tag, 1u, true, true);
    Expect(1u, 0u, "v118 keep-tag: an untracked pass invalidates the seed history");

    /* 反向 4：has_cpu_tags == 0（客户端不宣告种子）⇒ 保守路径，永远刷，并清历史。 */
    arena.PublishImportedScoped(owner, pub_tag, 1u, true, false);
    Expect(1u, 0u, "v118 keep-tag: without cpu tags every publish flushes");

    /* ⑦ 回退：`dagu-gpu-keep-clean-tag=0` ⇒ 精确回到 v117。
     * 先让 acquire 有机会清零（这里 last_cleaned_cpu_tag 已被上一步清 0），再确认
     * "acquire 之后同一 tag 必然重刷"这条 v117 行为恢复。 */
    ScopedAccess pub_tag2[1] = {{hA, 0u, 16u, 1u, 0xCCull}};
    arena.PublishImportedScoped(owner, pub_tag2, 1u, true, true);
    Expect(1u, 0u, "v118 keep-tag: a fresh cpu_tag flushes and records the cleaned window");
    arena.PublishImportedScoped(owner, pub_tag2, 1u, true, true);
    Expect(0u, 1u, "v118 keep-tag: the recorded window is reused while no retire intervenes");
    KeepCleanTagSetForTest(0);
    arena.AcquireImportedScoped(owner, acq_w, 1u, true);
    Expect(1u, 0u, "v118 fallback: the retire still flushes its GPU-written range");
    arena.PublishImportedScoped(owner, pub_tag2, 1u, true, true);
    Expect(1u, 0u, "v118 fallback (=0): the post-retire publish flushes again, exactly like v117");
    arena.PublishImportedScoped(owner, pub_tag2, 1u, true, true);
    Expect(0u, 1u, "v118 fallback (=0): seed-skip within a frame is unchanged from v117");

    Check(arena.Unmap(hA, owner) == Result::Ok && arena.Free(hA, owner) == Result::Ok,
          "v118 keep-tag: A unmaps and frees cleanly");
    Check(arena.CareCountForTest() == 0u, "v118 keep-tag: the care index is empty again");
    KeepCleanTagSetForTest(1);
}

/* 9) v118：0x17 CacheMaintPub / 0x18 CacheMaintAcq / 0x16 CacheMaintSkip 的发射与
 *    arg0 编码。host 的 DebugTrace 是真的环形区（steady_clock + 真 Record），所以
 *    这里可以直接 Snapshot 逐条断言，不需要真机：
 *      arg0 = (页数 << 16) | BO 数 —— trace.db 一算就是 MiB 与 BO 数；
 *      0x11 从此只属于回退全量路径（v117 两条 scoped 路径共用 0x11，真机 trace 里
 *      根本分不出 manifest 有没有生效）。 */
static VOID A650BoArenaScopedTrace()
{
    KeepCleanTagSetForTest(1);
    MockSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "v118 trace: arena init");
    static const UINT8 owner_storage = 0x7Fu;
    const VOID *const owner = &owner_storage;

    UINT64 hA = 0, hB = 0;
    Check(arena.ScopedSeedForTest(0x10000u, owner, 0x60000000ull, &hA) == Result::Ok,
          "v118 trace: BO A seeded (16 pages)");
    Check(arena.ScopedSeedForTest(0x10000u, owner, 0x61000000ull, &hB) == Result::Ok,
          "v118 trace: BO B seeded (16 pages)");
    Check(arena.Map(hA, 0x71001000ull, 3u, 0u, 2u, owner) == Result::Ok,
          "v118 trace: A maps into the care index");
    Check(arena.Map(hB, 0x71020000ull, 3u, 0u, 2u, owner) == Result::Ok,
          "v118 trace: B maps into the care index");

    TraceEvent ev[64];
    UINT32 n = 0;
    auto Find = [&](UINT32 id) -> const TraceEvent * {
        for (UINT32 i = 0; i < n; ++i) {
            if (ev[i].mod == (UINT8)TAG_GPU && ev[i].sub == (UINT8)GPU_BO &&
                ev[i].eventId == id) {
                return &ev[i];
            }
        }
        return nullptr;
    };

    DebugTrace::Enable(false);
    DebugTrace::Clear();
    DebugTrace::Enable(true);
    /* ① Submit 前：只命中 A 的 [0,4) 页（4 页、1 个 BO），B 没被 manifest 点名 ⇒ 跳过。 */
    ScopedAccess pubA[1] = {{hA, 0u, 4u, 3u, 0x51ull}};
    arena.PublishImportedScoped(owner, pubA, 1u, true, true);
    n = DebugTrace::Snapshot(ev, 64);
    const TraceEvent *pub = Find(0x17u);
    Check(pub != nullptr && pub->phase == kTracePhaseSpan,
          "v118 trace: the pre-submit scoped flush emits 0x17 CacheMaintPub");
    Check(pub != nullptr && (pub->arg0 >> 16) == 4ull && (pub->arg0 & 0xffffull) == 1ull,
          "v118 trace: 0x17 arg0 encodes 4 pages | 1 BO");
    const TraceEvent *skip_pub = Find(0x16u);
    Check(skip_pub != nullptr && skip_pub->arg0 == 1ull,
          "v118 trace: 0x16 CacheMaintSkip really fires (skipped=1) after a publish");
    Check(Find(0x11u) == nullptr,
          "v118 trace: the scoped publish path no longer reuses 0x11 (fallback-only)");

    /* ② 退休后：GPU 写了 A 的全部 16 页 ⇒ 0x18 带 (16 << 16) | 1；B 仍然跳过。 */
    DebugTrace::Enable(false);
    DebugTrace::Clear();
    DebugTrace::Enable(true);
    ScopedAccess acqA[1] = {{hA, 0u, 16u, 2u, 0ull}};
    arena.AcquireImportedScoped(owner, acqA, 1u, true);
    n = DebugTrace::Snapshot(ev, 64);
    const TraceEvent *acq = Find(0x18u);
    Check(acq != nullptr && acq->phase == kTracePhaseSpan,
          "v118 trace: the post-retire scoped flush emits 0x18 CacheMaintAcq");
    Check(acq != nullptr && (acq->arg0 >> 16) == 16ull && (acq->arg0 & 0xffffull) == 1ull,
          "v118 trace: 0x18 arg0 encodes 16 pages | 1 BO");
    const TraceEvent *skip_acq = Find(0x16u);
    Check(skip_acq != nullptr && skip_acq->arg0 == 1ull,
          "v118 trace: 0x16 also fires on the retire path (the unwritten BO is skipped)");
    Check(Find(0x11u) == nullptr,
          "v118 trace: the scoped retire path no longer reuses 0x11 (fallback-only)");

    DebugTrace::Enable(false);
    DebugTrace::Clear();
    Check(!DebugTrace::IsEnabled(), "v118 trace: the trace ring is left off for the other domains");
    Check(arena.Unmap(hA, owner) == Result::Ok && arena.Unmap(hB, owner) == Result::Ok,
          "v118 trace: both imports unmap cleanly");
    Check(arena.Free(hA, owner) == Result::Ok && arena.Free(hB, owner) == Result::Ok,
          "v118 trace: both imports free cleanly");
}

/* ---- v119：页属性钩子（A650BoArena.cpp 的 ExtentsPagesUncached host 替身）----
 * 钩子语义与内核那段**逐项对应**：返回 true = "这页归内核 DRAM 管"，并填 *attr；
 * 返回 false = "在内核管辖之外"（设备/固件帧缓冲），探测函数跳过它。
 * attr 位与 EXPORT_HDRS/osmfs/vm/memory_types.h 一致：0x6 = COHERENT|NOT_CACHEABLE
 * （write-combined），0x0 = 默认可缓存。 */

/* 16 MiB 扫描面的真实形态：每一页都是 write-combined ⇒ 整笔 BO 非可缓存。 */
static BOOL PagesUncachedAllWcHook(UINT64 pa, UINT64 bytes, UINT32 *attr_out)
{
    (void)pa;
    (void)bytes;
    if (attr_out) *attr_out = 0x6u;
    return true;
}

/* 设备/固件帧缓冲：整段都在内核 DRAM 之外（pmap_valid_address == false）⇒ 跳过。 */
static BOOL PagesUncachedOutsideDramHook(UINT64 pa, UINT64 bytes, UINT32 *attr_out)
{
    (void)pa;
    (void)bytes;
    (void)attr_out;
    return false;
}

/* 混合页：pa < 阈值的是 WC，最后一页是默认可缓存 ⇒ 必须 fail-closed。 */
static UINT64 gV119CacheableFromPa = 0;
static BOOL PagesUncachedMixedHook(UINT64 pa, UINT64 bytes, UINT32 *attr_out)
{
    (void)bytes;
    if (attr_out) *attr_out = (pa < gV119CacheableFromPa) ? 0x6u : 0x0u;
    return true;
}

/* 9) v119：`owner_uncached`（移植上游 Adreno740 `NativeAdrenoPagesUncached`）。
 *
 * 判据 fail-closed：**每一页**都非可缓存才免维护；只要有一页可缓存，整笔 BO 照旧
 * 维护。开关 `dagu-gpu-uncached-gate`（默认 1）=0 时连探测都不做，行为精确回退
 * v118。这里逐条钉住四件事，每条都配一条反向断言：
 *   ① 无钩子（= v118 的所有既有宿主用例）⇒ 仍维护、仍进 care_、Publish 照刷；
 *   ② 全非可缓存 + gate=1 ⇒ needs_cache_maint=false、**不进** care_，
 *      Publish 与 Acquire 都是 0 刷（0 CacheMaintPub / 0 CacheMaintAcq）；
 *   ③ 全非可缓存但 gate=0（回退开关）⇒ 强制 needs_cache_maint=true、正常刷；
 *   ④ 混合页（尾页可缓存）⇒ fail-closed 判 owner_uncached=false、照常维护；
 *   ⑤ 额外：全部页落在内核 DRAM 之外（固件帧缓冲形态）⇒ 同②，免维护。
 * 收尾必须把钩子与开关都还原，否则后面（以及重跑）所有用例都会被污染。 */
/* ---- 组：v120 BoFree 非阻塞状态机（per-BO free_fence 锁存与安全守卫）----
 * 真机 trace 中 BoFree 257–395 ms 的尖峰来自 100 ms WaitFenceTimeout 阻塞 Turnip
 * 的 retire->lock，连带拖慢同一把锁下的 BoAlloc。BoFree 现在只做零阻塞判定：
 *   - 从未映射（darwin_map_failure）→ 直接放行；
 *   - 映射过且 retired < need → 首次锁存 free_fence=clientLastFence，返回 Busy；
 *   - 后续帧抬高 clientLastFence 不得饿死**仍待释放**的 BO（retired >= free_fence 即放行）；
 *   - 连接断开清理（ReleaseAllFor）不受 free_fence 阻挡；
 *   - 没有任何后台 reaper 因 free_fence != 0 自动销毁未再次 Free 的 BO。
 *
 * v121 合同修正：BoFree 返回 Busy 只表示"这一轮围栏未退休"，BO 仍是活对象、所有权
 * 未交出。Turnip 的 darwin_cache_evict 按 "VK_NOT_READY keeps it" 保留缓存项并继续
 * 复用，因此客户端随后合法复用（Map / Lease / DescriptorForToken / Lookup(Many) /
 * HandleForToken / CpuToken / ...）时必须在同一把锁内撤销 free_fence（revive），
 * 不能拒成 Busy —— 否则 tu_bo_map 得到 VK_ERROR_MEMORY_MAP_FAILED，而 Mesa release
 * （-Db_ndebug=true）丢弃 tu_cs_reserve 的返回值，随后写 cs->cur == NULL 导致
 * backboardd SIGSEGV（实机 t=633.599s："BoCpuMap deferred (BO pending free)" 后
 * 紧接 "Corpse allowed 1 of 5"）。 */
static VOID A650BoArenaFreeFenceStateMachine()
{
    static int owner;
    static int other;
    static int fakeDescriptor;
    ReentrantSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "free-fence arena ready");

    UINT32 need = 0;
    UINT32 tok = 0;
    const UINT64 va = A650BoArena::kBoWindowIova + 0x30000;

    /* 未找到 / 归属不匹配 → Argument。 */
    Check(arena.CheckOrLatchFree(1, &owner, 100, true, 0, &need) == Result::Argument,
          "free-fence: unknown handle refused");
    UINT64 unmapped = 0;
    Check(arena.SeedHostTestEntry(0x1000, &owner, &unmapped) == Result::Ok,
          "free-fence: seed an unmapped BO");
    Check(arena.CheckOrLatchFree(unmapped, &other, 100, true, 0, &need) == Result::Argument,
          "free-fence: owner mismatch refused");

    /* 1) 未映射 BO：即使 retired < clientLastFence 也立即可释放（darwin_map_failure）。 */
    need = 0xdeadbeefu;
    Check(arena.CheckOrLatchFree(unmapped, &owner, 100, true, 0, &need) == Result::Ok,
          "free-fence: never-mapped BO is freed immediately despite retired < lastFence");
    Check(arena.Free(unmapped, &owner) == Result::Ok,
          "free-fence: never-mapped BO frees cleanly");
    Check(arena.Live() == 0, "free-fence: arena empty after the unmapped case");

    /* 2) 已映射 BO：首次 BoFree 时 retired < lastFence → 锁存 free_fence=lastFence 并 Busy。 */
    UINT64 h = 0;
    Check(arena.SeedHostTestEntry(0x2000, &owner, &h) == Result::Ok,
          "free-fence: seed a mapped BO");
    Check(arena.Map(h, va, 3, 1, 3, &owner) == Result::Ok, "free-fence: BO maps into GPU");
    need = 0;
    Check(arena.CheckOrLatchFree(h, &owner, 100, true, 0, &need) == Result::Busy,
          "free-fence: mapped BO is deferred while retired < lastFence");
    Check(need == 100u, "free-fence: need reports the client's last fence");
    Check(arena.Live() == 1, "free-fence: BO entry is kept after deferral");

    /* 3) 后续提交把 clientLastFence 推到 105，retired=100 已 >= free_fence=100
     *    （即使 retired < clientLastFence）→ 第二次 BoFree 立即 Ok，无饥饿。 */
    need = 0;
    Check(arena.CheckOrLatchFree(h, &owner, 105, true, 100, &need) == Result::Ok,
          "free-fence: retired >= latched free_fence releases despite newer clientLastFence");
    Check(need == 100u, "free-fence: need stays pinned to the latched free_fence");
    Check(arena.Free(h, &owner) == Result::Ok,
          "free-fence: BO frees once retired reaches free_fence");
    Check(arena.Live() == 0, "free-fence: arena empty after the first state machine");

    /* 4) v121：free_fence 锁存后，Map / CpuMap(Lease) / token 门禁 / 查询必须 revive
     *    （清标记）并成功，而不是 v120 那样拒成 Busy。 */
    UINT64 gpu = 0;
    Check(arena.SeedHostTestEntry(0x2000, &owner, &gpu, &fakeDescriptor) == Result::Ok,
          "free-fence: seed a BO with an owning descriptor");
    Check(arena.Map(gpu, va + 0x10000, 3, 1, 3, &owner) == Result::Ok,
          "free-fence: BO maps before deferral");
    Check(arena.CheckOrLatchFree(gpu, &owner, 200, true, 150, &need) == Result::Busy,
          "free-fence: retired 150 < lastFence 200 latches free_fence=200");
    Check(need == 200u, "free-fence: need is 200 after latching");
    Check(arena.FreeFenceForTest(gpu) == 200u,
          "free-fence: pending-free marker is observable on the live BO");
    /* 没有后台 reaper 会因 free_fence 自动销毁活 BO（ReapOrphans 只收 orphaned）。 */
    Check(arena.ReapOrphans() == 0 && arena.Live() == 1,
          "free-fence: no background reaper destroys a pending-free BO");
    /* 4a) Map 复用：先 Unmap 摘掉旧映射（Unmap 不清 free_fence），再 Map 新地址。 */
    Check(arena.Unmap(gpu, &owner) == Result::Ok,
          "free-fence: pending-free BO can still be unmapped");
    Check(arena.FreeFenceForTest(gpu) == 200u,
          "free-fence: Unmap does not clear the pending-free marker");
    const UINT32 mapsBefore = smmu.maps;
    Check(arena.Map(gpu, va + 0x20000, 1, 1, 3, &owner) == Result::Ok,
          "free-fence: Map revives a pending-free BO instead of returning Busy");
    Check(arena.FreeFenceForTest(gpu) == 0u,
          "free-fence: successful Map clears the pending-free marker");
    Check(smmu.maps == mapsBefore + 1,
          "free-fence: revived Map really reaches the SMMU");
    /* 4b) Lease 复用：成功 + 清零。 */
    Check(arena.CheckOrLatchFree(gpu, &owner, 210, true, 150, &need) == Result::Busy,
          "free-fence: re-latch after Map revival");
    Check(arena.FreeFenceForTest(gpu) == 210u, "free-fence: marker latched again");
    Check(arena.Lease(gpu, &tok, &owner) == Result::Ok,
          "free-fence: Lease revives a pending-free BO instead of returning Busy");
    Check(arena.FreeFenceForTest(gpu) == 0u,
          "free-fence: successful Lease clears the pending-free marker");
    /* 4c) DescriptorForToken 门禁（与 kernel 共用的 TokenGateLocked）：别的 owner 失败
     *     且不得 revive；合法持有者成功并 revive。 */
    Check(arena.CheckOrLatchFree(gpu, &owner, 220, true, 150, &need) == Result::Busy &&
              arena.FreeFenceForTest(gpu) == 220u,
          "free-fence: re-latch before the token-gate checks");
    Check(!arena.TokenGateForTest(tok, &other),
          "free-fence: token gate refuses another connection owner");
    Check(arena.FreeFenceForTest(gpu) == 220u,
          "free-fence: a refused token gate does not revive the BO");
    Check(arena.TokenGateForTest(tok, &owner),
          "free-fence: DescriptorForToken gate accepts the leased BO");
    Check(arena.FreeFenceForTest(gpu) == 0u,
          "free-fence: the token gate revives the BO it hands out");
    Check(arena.Unlease(gpu, tok, &owner) == Result::Ok,
          "free-fence: the token-gate check releases its CPU lease");
    /* 4d) 查询 / 提交引用（Lookup / LookupMany）同样 revive。 */
    Check(arena.CheckOrLatchFree(gpu, &owner, 230, true, 150, &need) == Result::Busy,
          "free-fence: re-latch before query revival");
    UINT64 q_iova = 0;
    Check(arena.Lookup(gpu, &q_iova, nullptr, &owner) == Result::Ok,
          "free-fence: Lookup succeeds on a pending-free BO");
    Check(arena.FreeFenceForTest(gpu) == 0u,
          "free-fence: Lookup revives the pending-free BO");
    Check(arena.CheckOrLatchFree(gpu, &owner, 240, true, 150, &need) == Result::Busy,
          "free-fence: re-latch before Submit-reference revival");
    abi::SubmitBuffer ib[1] = {};
    ib[0].handle = gpu;
    ib[0].iova = va + 0x20000;
    ib[0].bytes = 0x100u;
    UINT64 out_iova = 0;
    UINT32 out_len = 0;
    Check(arena.LookupMany(ib, 1, &owner, 0, &out_iova, &out_len) == Result::Ok,
          "free-fence: Submit validation succeeds on a pending-free BO");
    Check(arena.FreeFenceForTest(gpu) == 0u,
          "free-fence: Submit reference revives the pending-free BO");

    /* 5) 仍未复用（free_fence 保持锁存）时重复 BoFree：新 clientLastFence 不得覆盖
     *    free_fence，仍持续 Busy；直到 retired >= free_fence 才放行。 */
    Check(arena.CheckOrLatchFree(gpu, &owner, 400, true, 150, &need) == Result::Busy,
          "free-fence: re-latch for the no-reuse starvation check");
    need = 0;
    Check(arena.CheckOrLatchFree(gpu, &owner, 500, true, 199, &need) == Result::Busy,
          "free-fence: repeated BoFree below free_fence stays Busy");
    Check(need == 400u, "free-fence: free_fence is not overwritten by a newer clientLastFence");
    need = 0;
    Check(arena.CheckOrLatchFree(gpu, &owner, 500, true, 400, &need) == Result::Ok,
          "free-fence: retired == free_fence releases even while retired < clientLastFence");
    Check(need == 400u, "free-fence: need is still the latched 400");
    Check(arena.Free(gpu, &owner) == Result::Ok,
          "free-fence: BO frees after the repeated-deferral case");
    Check(arena.Live() == 0, "free-fence: arena empty after the guard checks");

    /* 6) 连接断开清理路径（ReleaseAllFor）不受 free_fence 阻挡。 */
    UINT64 closing = 0;
    Check(arena.SeedHostTestEntry(0x1000, &owner, &closing) == Result::Ok,
          "free-fence: seed a closing BO");
    Check(arena.Map(closing, va + 0x30000, 3, 1, 3, &owner) == Result::Ok,
          "free-fence: closing BO maps");
    Check(arena.CheckOrLatchFree(closing, &owner, 300, true, 0, &need) == Result::Busy,
          "free-fence: closing BO latches free_fence=300");
    Check(arena.ReleaseAllFor(&owner, 58) == 1,
          "free-fence: ReleaseAllFor reclaims a pending-free BO on client close");
    Check(arena.Live() == 0, "free-fence: arena empty after the close path");
}

/* ---- 组：v121 Turnip darwin_cache_evict → BoFree Busy → 合法复用 revive ----
 * 实机路径（UniXNU/.cache/mesa-work/src/freedreno/vulkan/tu_knl_darwin.cc:782-789，
 * 1 秒定时器 darwin_cache_trim → darwin_cache_evict）：
 *   1. darwin_release_native 先 BoCpuUnmap（Unlease）再 BoFree；
 *   2. BoFree 因 retired < clientLastFence 返回 Busy，内核锁存 free_fence；Turnip
 *      按 "VK_NOT_READY keeps it" 把 BO 留在 retire->cache[]；
 *   3. 客户端复用该缓存 BO：BoCpuMap（Lease）、BoMap、提交引用（LookupMany）都必须
 *      成功并清除 free_fence（revive）；否则 Lease 返回 Busy → BoCpuMap 返回
 *      kIOReturnBusy → tu_bo_map 返回 VK_ERROR_MEMORY_MAP_FAILED（-5），而 Mesa
 *      release（-Db_ndebug=true）丢弃 tu_cs_reserve 的返回值，随后向 cs->cur == NULL
 *      写命令 → backboardd SIGSEGV（实机 t=633.599s："BoCpuMap deferred (BO pending
 *      free): handle=0x40000002b" 后紧接 "Corpse allowed 1 of 5"）；
 *   4. 之后再次 BoFree 必须锁存**新的** clientLastFence（不是旧的），围栏退休后才释放。 */
static VOID A650BoArenaTurnipCacheEvictRevive()
{
    static int owner;
    static int fakeDescriptor;
    ReentrantSmmu smmu;
    A650BoArena arena;
    Check(arena.Init(&smmu) == Result::Ok, "turnip-evict: arena ready");
    const UINT64 va = A650BoArena::kBoWindowIova + 0x40000;
    UINT64 h = 0;
    Check(arena.SeedHostTestEntry(0x4000, &owner, &h, &fakeDescriptor) == Result::Ok,
          "turnip-evict: seed the cached BO");
    Check(arena.Map(h, va, 3, 1, 3, &owner) == Result::Ok,
          "turnip-evict: BO is GPU-mapped for the old frame");
    UINT32 tok = 0;
    Check(arena.Lease(h, &tok, &owner) == Result::Ok,
          "turnip-evict: BoCpuMap leases the BO");
    Check(arena.Unlease(h, tok, &owner) == Result::Ok,
          "turnip-evict: BoCpuUnmap releases the CPU lease before BoFree");
    /* BoCpuUnmap 之后 BoFree：retired=250 < clientLastFence=300 → Busy + 锁存。 */
    UINT32 need = 0;
    Check(arena.CheckOrLatchFree(h, &owner, 300, true, 250, &need) == Result::Busy,
          "turnip-evict: BoFree returns Busy and keeps the BO alive");
    Check(need == 300u && arena.FreeFenceForTest(h) == 300u && arena.Live() == 1,
          "turnip-evict: Busy latches free_fence=300 without freeing the BO");
    /* 复用①：BoCpuMap（Lease）→ 必须 revive，而不是 BoCpuMap deferred/Busy。 */
    Check(arena.Lease(h, &tok, &owner) == Result::Ok,
          "turnip-evict: reusing the cached BO via BoCpuMap succeeds");
    Check(arena.FreeFenceForTest(h) == 0u,
          "turnip-evict: Lease clears free_fence (revive)");
    Check(arena.TokenGateForTest(tok, &owner),
          "turnip-evict: DescriptorForToken gate accepts the revived leased BO");
    Check(arena.Unlease(h, tok, &owner) == Result::Ok,
          "turnip-evict: CPU lease released again");
    /* 复用②：GPU 侧 Unmap + 再 Map（BoMap）→ 同样 revive。 */
    Check(arena.Unmap(h, &owner) == Result::Ok, "turnip-evict: GPU unmap before re-map");
    Check(arena.CheckOrLatchFree(h, &owner, 400, true, 250, &need) == Result::Busy &&
              arena.FreeFenceForTest(h) == 400u,
          "turnip-evict: second BoFree latches free_fence=400");
    Check(arena.Map(h, va + 0x10000, 3, 1, 3, &owner) == Result::Ok,
          "turnip-evict: reusing the cached BO via BoMap succeeds");
    Check(arena.FreeFenceForTest(h) == 0u,
          "turnip-evict: Map clears free_fence (revive)");
    /* 复用③：提交引用（LookupMany）→ 同样 revive。 */
    Check(arena.CheckOrLatchFree(h, &owner, 450, true, 250, &need) == Result::Busy &&
              arena.FreeFenceForTest(h) == 450u,
          "turnip-evict: third BoFree latches free_fence=450");
    abi::SubmitBuffer ib[1] = {};
    ib[0].handle = h;
    ib[0].iova = va + 0x10000;
    ib[0].bytes = 0x100u;
    UINT64 out_iova = 0;
    UINT32 out_len = 0;
    Check(arena.LookupMany(ib, 1, &owner, 0, &out_iova, &out_len) == Result::Ok,
          "turnip-evict: a new Submit referencing the cached BO succeeds");
    Check(arena.FreeFenceForTest(h) == 0u,
          "turnip-evict: Submit reference revives the BO");
    /* 后续 BoFree：锁存新的 clientLastFence=500（旧 300/400/450 不得残留）。 */
    need = 0;
    Check(arena.CheckOrLatchFree(h, &owner, 500, true, 450, &need) == Result::Busy,
          "turnip-evict: next BoFree defers with the new last fence");
    Check(need == 500u && arena.FreeFenceForTest(h) == 500u,
          "turnip-evict: the new clientLastFence (500) is latched, not a stale one");
    need = 0;
    Check(arena.CheckOrLatchFree(h, &owner, 500, true, 500, &need) == Result::Ok &&
              need == 500u,
          "turnip-evict: once retired >= new free_fence the release is allowed");
    Check(arena.Free(h, &owner) == Result::Ok,
          "turnip-evict: the BO frees after the fence retires");
    Check(arena.Live() == 0, "turnip-evict: arena empty at the end");
}

static VOID V119OwnerUncachedGate()
{
    static const UINT8 owner_storage = 0x7Cu;
    const VOID *const owner = &owner_storage;
    UINT64 flushes = 0;
    UINT64 skips = 0;

    /* ① 默认：没有钩子 ⇒ 探测一律返回"可缓存"，v118 语义零回归。 */
    {
        PagesUncachedSetForTest(nullptr);
        UncachedGateSetForTest(1);
        MockSmmu smmu;
        A650BoArena arena;
        Check(arena.Init(&smmu) == Result::Ok, "v119 gate: arena init (default, no hook)");
        UINT64 h = 0;
        Check(arena.ScopedSeedForTest(0x10000u, owner, 0x40000000ull, &h) == Result::Ok,
              "v119 gate: imported writable BO seeded (16 pages, default path)");
        Check(arena.Map(h, 0x70001000ull, 3u, 0u, 2u, owner) == Result::Ok,
              "v119 gate: the import maps as a non-coherent writable BO");
        Check(arena.OwnerUncachedForTest(h) == false,
              "v119 gate: with no probe the BO is classified as cacheable");
        Check(arena.NeedsCacheMaintForTest(h) == true,
              "v119 gate: ... so it still needs cache maintenance (v118 unchanged)");
        Check(arena.CareCountForTest() == 1u && arena.CareHasHandleForTest(h),
              "v119 gate: ... and still enters the care index");
        arena.CacheMaintStats(&flushes, &skips);
        const UINT64 f0 = flushes;
        ScopedAccess pub[1] = {{h, 0u, 16u, 1u, 0xA1ull}};
        arena.PublishImportedScoped(owner, pub, 1u, true, true);
        arena.CacheMaintStats(&flushes, &skips);
        Check(flushes == f0 + 1ull, "v119 gate: Publish still flushes it (no regression)");
        Check(arena.Unmap(h, owner) == Result::Ok && arena.Free(h, owner) == Result::Ok,
              "v119 gate: the default-path BO unmaps and frees cleanly");
    }

    /* ② 全非可缓存（16 MiB 扫描面形态）+ gate=1 ⇒ 整笔 BO 免维护。 */
    {
        PagesUncachedSetForTest(PagesUncachedAllWcHook);
        UncachedGateSetForTest(1);
        MockSmmu smmu;
        A650BoArena arena;
        Check(arena.Init(&smmu) == Result::Ok, "v119 gate: arena init (all write-combined)");
        UINT64 h = 0;
        Check(arena.ScopedSeedForTest(0x1000000u, owner, 0x48000000ull, &h) == Result::Ok,
              "v119 gate: the 16 MiB scanout import is seeded (4096 pages)");
        Check(arena.Map(h, 0x70100000ull, 3u, 0u, 2u, owner) == Result::Ok,
              "v119 gate: it maps as a non-coherent writable import");
        Check(arena.OwnerUncachedForTest(h) == true,
              "v119 gate: every page is write-combined => owner_uncached");
        Check(arena.NeedsCacheMaintForTest(h) == false,
              "v119 gate: gate=1 clears needs_cache_maint for the whole BO");
        Check(arena.CareCountForTest() == 0u && !arena.CareHasHandleForTest(h),
              "v119 gate: an exempt BO never enters the care index");
        arena.CacheMaintStats(&flushes, &skips);
        const UINT64 f0 = flushes, s0 = skips;
        /* Publish 与 Acquire 各走一遍：care_ 是这两条（以及全量回退）唯一的入口，
         * 不在册 ⇒ 一个字节都不刷。 */
        ScopedAccess pub[1] = {{h, 0u, 4096u, 3u, 0xB2ull}};
        arena.PublishImportedScoped(owner, pub, 1u, true, true);
        ScopedAccess acq[1] = {{h, 0u, 4096u, 2u, 0ull}};
        arena.AcquireImportedScoped(owner, acq, 1u, true);
        arena.CacheMaintStats(&flushes, &skips);
        Check(flushes == f0 && skips == s0,
              "v119 gate: 0 CacheMaintPub / 0 CacheMaintAcq for the exempt BO (4096 pages)");
        UINT64 gen = 99;
        Check(arena.SurfaceGen(owner, h, &gen) == Result::Ok && gen == 0ull,
              "v119 gate: a retire that never flushes does not advance the generation");
        Check(arena.Unmap(h, owner) == Result::Ok && arena.Free(h, owner) == Result::Ok,
              "v119 gate: the exempt BO unmaps and frees cleanly");
    }

    /* ③ 同样的页属性，但 `dagu-gpu-uncached-gate=0`：连探测都不做，精确回退 v118。 */
    {
        PagesUncachedSetForTest(PagesUncachedAllWcHook);
        UncachedGateSetForTest(0);
        MockSmmu smmu;
        A650BoArena arena;
        Check(arena.Init(&smmu) == Result::Ok, "v119 gate: arena init (gate=0 fallback)");
        UINT64 h = 0;
        Check(arena.ScopedSeedForTest(0x1000000u, owner, 0x4C000000ull, &h) == Result::Ok,
              "v119 gate: the fallback-path import is seeded");
        Check(arena.Map(h, 0x70200000ull, 3u, 0u, 2u, owner) == Result::Ok,
              "v119 gate: it maps under gate=0");
        Check(arena.OwnerUncachedForTest(h) == false,
              "v119 gate: gate=0 does not even run the probe");
        Check(arena.NeedsCacheMaintForTest(h) == true,
              "v119 gate: gate=0 forces needs_cache_maint back on");
        Check(arena.CareCountForTest() == 1u && arena.CareHasHandleForTest(h),
              "v119 gate: gate=0 puts the BO back into the care index");
        arena.CacheMaintStats(&flushes, &skips);
        const UINT64 f0 = flushes;
        ScopedAccess pub[1] = {{h, 0u, 4096u, 3u, 0xC3ull}};
        arena.PublishImportedScoped(owner, pub, 1u, true, true);
        arena.CacheMaintStats(&flushes, &skips);
        Check(flushes == f0 + 1ull, "v119 gate: gate=0 flushes exactly like v118");
        Check(arena.Unmap(h, owner) == Result::Ok && arena.Free(h, owner) == Result::Ok,
              "v119 gate: the fallback BO unmaps and frees cleanly");
    }

    /* ④ 混合页：尾页可缓存 ⇒ fail-closed，整笔 BO 照旧维护（这是这条判据的安全边界，
     * 单独一页可缓存就跳维护会让那条 CPU 脏行永远刷不出去）。 */
    {
        UncachedGateSetForTest(1);
        const UINT64 pa = 0x50000000ull;
        gV119CacheableFromPa = pa + 0xF000ull;   /* 16 页里的最后一页 */
        PagesUncachedSetForTest(PagesUncachedMixedHook);
        MockSmmu smmu;
        A650BoArena arena;
        Check(arena.Init(&smmu) == Result::Ok, "v119 gate: arena init (mixed pages)");
        UINT64 h = 0;
        Check(arena.ScopedSeedForTest(0x10000u, owner, pa, &h) == Result::Ok,
              "v119 gate: the mixed-page import is seeded");
        Check(arena.Map(h, 0x70300000ull, 3u, 0u, 2u, owner) == Result::Ok,
              "v119 gate: the mixed-page import maps");
        Check(arena.OwnerUncachedForTest(h) == false,
              "v119 gate: one cacheable page makes the whole BO cacheable (fail-closed)");
        Check(arena.NeedsCacheMaintForTest(h) == true,
              "v119 gate: the mixed-page BO keeps its cache maintenance");
        Check(arena.CareCountForTest() == 1u && arena.CareHasHandleForTest(h),
              "v119 gate: the mixed-page BO stays in the care index");
        arena.CacheMaintStats(&flushes, &skips);
        const UINT64 f0 = flushes;
        ScopedAccess pub[1] = {{h, 0u, 16u, 1u, 0xD4ull}};
        arena.PublishImportedScoped(owner, pub, 1u, true, true);
        arena.CacheMaintStats(&flushes, &skips);
        Check(flushes == f0 + 1ull, "v119 gate: the mixed-page BO is flushed normally");
        Check(arena.Unmap(h, owner) == Result::Ok && arena.Free(h, owner) == Result::Ok,
              "v119 gate: the mixed-page BO unmaps and frees cleanly");
    }

    /* ⑤ 全部页都在内核 DRAM 之外（固件帧缓冲形态）⇒ pmap_valid_address 全 false
     * ⇒ 非可缓存 ⇒ 免维护。这条与上游 `if (!kernelPage(page)) continue;` 逐字对应。 */
    {
        PagesUncachedSetForTest(PagesUncachedOutsideDramHook);
        UncachedGateSetForTest(1);
        MockSmmu smmu;
        A650BoArena arena;
        Check(arena.Init(&smmu) == Result::Ok, "v119 gate: arena init (outside kernel DRAM)");
        UINT64 h = 0;
        Check(arena.ScopedSeedForTest(0x10000u, owner, 0x60000000ull, &h) == Result::Ok,
              "v119 gate: the firmware-framebuffer-shaped import is seeded");
        Check(arena.Map(h, 0x70400000ull, 3u, 0u, 2u, owner) == Result::Ok,
              "v119 gate: it maps as a non-coherent writable import");
        Check(arena.OwnerUncachedForTest(h) == true,
              "v119 gate: pages outside kernel DRAM are never cached => owner_uncached");
        Check(arena.NeedsCacheMaintForTest(h) == false,
              "v119 gate: ... so the BO is exempt from maintenance as well");
        Check(arena.CareCountForTest() == 0u, "v119 gate: ... and stays out of care_");
        Check(arena.Unmap(h, owner) == Result::Ok && arena.Free(h, owner) == Result::Ok,
              "v119 gate: the device-memory BO unmaps and frees cleanly");
    }

    /* 收尾：钩子与开关都还原（等价于"没有 boot-arg"的出厂态），不污染后续用例。 */
    PagesUncachedSetForTest(nullptr);
    UncachedGateSetForTest(1);
    gV119CacheableFromPa = 0;
    Check(true, "v119 gate: hook and gate restored to the shipped defaults");
}

VOID RunBoTests()
{
    A650BoArenaContract();
    A650BoArenaConcurrentMap();
    A650BoArenaBuildSpans();
    A650BoArenaLeaseContract();
    A650BoArenaReleaseAllFor();
    A650BoArenaSlotBounds();
    A650ArenaCapacityContract();
    A650BoArenaPerVmIsolation();
    A650BoArenaLookupMany();
    A650BoArenaMaintPins();
    A650BoArenaScopedManifest();
    A650BoArenaScopedKeepCleanTag();
    A650BoArenaScopedTrace();
    V119OwnerUncachedGate();

    A650BoArenaFreeFenceStateMachine();
    A650BoArenaTurnipCacheEvictRevive();
}

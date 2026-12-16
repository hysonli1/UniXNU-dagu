/* test_video_surface.cpp —— DaguVideoSurface（M2 IOSurface 桥接层）host 侧回归
 *
 * 覆盖：
 *   1) VerifyPrologueBytes：逐字节通过 / 单 bit 翻转即失败（fail-closed）；
 *   2) SurfaceBridge::MapById：完整成功 + 4 条中间失败路径（lock / mem_desc / map /
 *      geometry）全部回退，断言"零泄漏"（surface / lock / map 三个计数回零）；
 *   3) MarkDirty：lock+unlock 成对计数；空指针 / 未 valid / 无 surface 一律拒绝；
 *   4) Unmap：解映射 + 释放 + 归零，且可重复调用（第二次不再回调）；
 *   5) CopyIris2Nv12ToSurface：128x128（tight bpr=128 与 padded bpr=192）与
 *      1920x1080（bpr=1920）逐字节比对，并核对 cache_clean 的**精确范围**；
 *      另测 packed NV12（plane_count=0）的 uv_offset = y_bpr*height 回退；
 *   5b) v142 的两个 iPadOS 真实几何回归：`plane[1].offset + alloc > dst->size` 但像素行
 *      装得下 -> 必须拷成功（钳到 dst->size）；1920x1088 宏块补齐的解码高度 -> 只拷
 *      IOSurface 的 1920x1080（1080 Y + 540 UV），一个字节都不越过 dst->size；
 *   6) 越界 / 奇数尺寸 / 源截断 / 目标截断一律拒绝。
 *   7) v144 像素格式分派：ClassifySurfaceFormat 覆盖 '420v'/'420f'/'L008'/
 *      'x420'/'xf20'/0/'BGRA' 与 plane_count 组合；'L008' 按实机几何
 *      （pl=0, 1280x720, bpr=1280, size=925696）只写 Y、1088->1080 裁剪、
 *      越界仍是 -9；'x420'/'xf20'/'BGRA' 返回 -10 而不是 -9。
 *
 * 编译：直接 #include 被测实现（本文件由 run-host-tests.sh 以 test_*.cpp 自动纳入）。
 * 因此先定义 DAGU_VIDEO_HOST_TEST，让 .cpp 不引 <IOKit/...>。
 */
#define DAGU_VIDEO_HOST_TEST 1

#include <cstdio>

#include "../services/DaguVideoSurface.cpp"

using namespace dagu_video;

namespace {

/* ------------------------------------------------------------------ *
 * 断言与计数
 * ------------------------------------------------------------------ */
int g_checks = 0;
int g_fails = 0;

void Check(const char *label, bool cond)
{
    ++g_checks;
    if (!cond) {
        ++g_fails;
        std::printf("FAIL %s\n", label);
    }
}

void CheckI32(const char *label, INT32 got, INT32 want)
{
    ++g_checks;
    if (got != want) {
        ++g_fails;
        std::printf("FAIL %s: got %d want %d\n", label, (int)got, (int)want);
    }
}

/* ------------------------------------------------------------------ *
 * 假 ops：所有回调只改计数，失败注入由 FakeState 的 fail_* 控制
 * ------------------------------------------------------------------ */
struct FakeState {
    int live_surface;   /* lookup +1 / release -1 */
    int lock_depth;     /* lock +1 / unlock -1 */
    int live_map;       /* map_mem_desc +1 / unmap_mem_desc -1 */
    int lookups;
    int releases;
    int locks;
    int unlocks;
    int map_calls;
    int unmap_calls;
    int geom_calls;
    int fail_lookup;
    int fail_lock;
    int fail_unlock;
    int fail_memdesc;
    int fail_map;
    int fail_geometry;
    UINT32 expect_id;
    UINT32 w;
    UINT32 h;
    UINT32 pf;
    UINT32 pc;
    UINT32 bpr0, bpr1, off0, off1, alloc0, alloc1;
    UINT8 *va;
    UINT32 size;
};

FakeState g_f;

void ResetFake()
{
    g_f.live_surface = 0;
    g_f.lock_depth = 0;
    g_f.live_map = 0;
    g_f.lookups = 0;
    g_f.releases = 0;
    g_f.locks = 0;
    g_f.unlocks = 0;
    g_f.map_calls = 0;
    g_f.unmap_calls = 0;
    g_f.geom_calls = 0;
    g_f.fail_lookup = 0;
    g_f.fail_lock = 0;
    g_f.fail_unlock = 0;
    g_f.fail_memdesc = 0;
    g_f.fail_map = 0;
    g_f.fail_geometry = 0;
    g_f.expect_id = 0x2A2Au;
    g_f.w = 128u;
    g_f.h = 128u;
    g_f.pf = 0x34323076u; /* '420v' */
    g_f.pc = 2u;
    g_f.bpr0 = 128u;
    g_f.bpr1 = 128u;
    g_f.off0 = 0u;
    g_f.off1 = 128u * 128u;
    g_f.alloc0 = 128u * 128u;
    g_f.alloc1 = 128u * 64u;
    g_f.va = nullptr;
    g_f.size = 0u;
}

bool NoLeaks()
{
    return g_f.live_surface == 0 && g_f.lock_depth == 0 && g_f.live_map == 0;
}

/* 哨兵指针：只要���被误当作对象解引用就不会崩（回调里只比较，不 deref） */
VOID *const kSurfaceTag = reinterpret_cast<VOID *>(static_cast<UINTPTR>(0x1000u));
VOID *const kDescTag = reinterpret_cast<VOID *>(static_cast<UINTPTR>(0x2000u));
VOID *const kMapTag = reinterpret_cast<VOID *>(static_cast<UINTPTR>(0x3000u));

VOID *FakeLookup(VOID *ctx, UINT32 surface_id, VOID *task)
{
    (VOID)task;
    FakeState *f = static_cast<FakeState *>(ctx);
    ++f->lookups;
    if (f->fail_lookup || surface_id != f->expect_id) {
        return nullptr;
    }
    ++f->live_surface;
    return kSurfaceTag;
}

VOID FakeRelease(VOID *ctx, VOID *surface)
{
    FakeState *f = static_cast<FakeState *>(ctx);
    Check("release: surface 必须是 lookup 的返回", surface == kSurfaceTag);
    ++f->releases;
    --f->live_surface;
}

INT32 FakeLock(VOID *ctx, VOID *surface, UINT32 options)
{
    FakeState *f = static_cast<FakeState *>(ctx);
    Check("lock: options == 0", options == 0u);
    Check("lock: surface 非空", surface == kSurfaceTag);
    ++f->locks;
    if (f->fail_lock) {
        return -1;
    }
    ++f->lock_depth;
    return 0;
}

INT32 FakeUnlock(VOID *ctx, VOID *surface, UINT32 options)
{
    FakeState *f = static_cast<FakeState *>(ctx);
    Check("unlock: options == 0", options == 0u);
    Check("unlock: surface 非空", surface == kSurfaceTag);
    ++f->unlocks;
    if (f->lock_depth > 0) {
        --f->lock_depth;
    }
    return f->fail_unlock ? -1 : 0;
}

VOID *FakeGetMemDesc(VOID *ctx, VOID *surface)
{
    FakeState *f = static_cast<FakeState *>(ctx);
    Check("get_mem_desc: surface 非空", surface == kSurfaceTag);
    return f->fail_memdesc ? nullptr : kDescTag;
}

INT32 FakeMapMemDesc(VOID *ctx, VOID *mem_desc, VOID **out_map, UINT8 **out_va, UINT32 *out_size)
{
    FakeState *f = static_cast<FakeState *>(ctx);
    Check("map_mem_desc: desc", mem_desc == kDescTag);
    ++f->map_calls;
    if (f->fail_map) {
        return kSurfaceErrMap;
    }
    *out_map = kMapTag;
    *out_va = f->va;
    *out_size = f->size;
    ++f->live_map;
    return kSurfaceOk;
}

VOID FakeUnmapMemDesc(VOID *ctx, VOID *mem_map, VOID *mem_desc)
{
    FakeState *f = static_cast<FakeState *>(ctx);
    Check("unmap: map tag", mem_map == kMapTag);
    Check("unmap: desc tag", mem_desc == kDescTag);
    ++f->unmap_calls;
    if (f->live_map > 0) {
        --f->live_map;
    }
}

INT32 FakeQueryGeometry(VOID *ctx, VOID *surface, MappedSurface *out)
{
    FakeState *f = static_cast<FakeState *>(ctx);
    Check("geometry: surface", surface == kSurfaceTag);
    ++f->geom_calls;
    if (f->fail_geometry) {
        return kSurfaceErrGeometry;
    }
    out->width = f->w;
    out->height = f->h;
    out->pixel_format = f->pf;
    out->plane_count = f->pc;
    out->planes[0].width = f->w;
    out->planes[0].height = f->h;
    out->planes[0].bytes_per_row = f->bpr0;
    out->planes[0].offset = f->off0;
    out->planes[0].alloc_size = f->alloc0;
    if (f->pc >= 2u) {
        out->planes[1].width = f->w;
        out->planes[1].height = f->h >> 1u;
        out->planes[1].bytes_per_row = f->bpr1;
        out->planes[1].offset = f->off1;
        out->planes[1].alloc_size = f->alloc1;
    }
    return kSurfaceOk;
}

/* v139：真实 KTrampolineQueryGeometry 对 1D raw-byte surface（kIOSurfaceAllocSize 建的
 * 码流 ring）的产出 —— planeCount=0、w=h=bpr=0，只有 size；判定交给被测的纯函数
 * SurfaceGeometryUsable()，因此这里测到的是**内核真正会走的那条真值**。 */
INT32 FakeQueryGeometryRaw1D(VOID *ctx, VOID *surface, MappedSurface *out)
{
    FakeState *f = static_cast<FakeState *>(ctx);
    Check("raw1d geometry: surface", surface == kSurfaceTag);
    ++f->geom_calls;
    out->pixel_format = f->pf;
    out->plane_count = 0u;
    out->width = 0u;
    out->height = 0u;
    out->planes[0].width = 0u;
    out->planes[0].height = 0u;
    out->planes[0].bytes_per_row = 0u;
    out->planes[0].offset = 0u;
    out->planes[0].alloc_size = 0u;
    return (SurfaceGeometryUsable(out) != false) ? kSurfaceOk : kSurfaceErrGeometry;
}

struct CleanRec {
    VOID *va;
    UINT32 len;
};

CleanRec g_clean[8];
int g_clean_n = 0;

void FakeCacheClean(VOID *ctx, VOID *va, UINT32 len)
{
    (VOID)ctx;
    if (g_clean_n < 8) {
        g_clean[g_clean_n].va = va;
        g_clean[g_clean_n].len = len;
        ++g_clean_n;
    }
}

/* ---- v152：零拷贝路径的两个可选回调的假实现 ---- */
int g_phys_calls = 0;
int g_inv_calls = 0;
UINT32 g_phys_cap = 0;
UINT64 g_inv_va = 0;
UINT32 g_inv_len = 0;

INT32 FakeGetPhysPages(VOID *ctx, VOID *mem_desc, UINT64 *out_pas, UINT32 cap_pages,
                       UINT32 *out_count)
{
    (VOID)ctx;
    ++g_phys_calls;
    if (mem_desc != kDescTag || out_pas == nullptr || out_count == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    g_phys_cap = cap_pages;
    const UINT32 n = (cap_pages < 2u) ? cap_pages : 2u;
    for (UINT32 i = 0; i < n; ++i) {
        out_pas[i] = 0x20000000ULL + static_cast<UINT64>(i) * 4096u;
    }
    *out_count = n;
    return kSurfaceOk;
}

VOID FakeCacheInvClean(VOID *ctx, VOID *va, UINT32 len)
{
    (VOID)ctx;
    ++g_inv_calls;
    g_inv_va = reinterpret_cast<UINT64>(va);
    g_inv_len = len;
}

SurfaceOps MakeOps()
{
    SurfaceOps ops;
    /* v152：新回调追加在表末尾，这里必须显式清零（否则未初始化字段是栈上的垃圾） */
    memset(&ops, 0, sizeof(ops));
    ops.lookup_surface = &FakeLookup;
    ops.release_surface = &FakeRelease;
    ops.device_lock = &FakeLock;
    ops.device_unlock = &FakeUnlock;
    ops.get_mem_desc = &FakeGetMemDesc;
    ops.map_mem_desc = &FakeMapMemDesc;
    ops.unmap_mem_desc = &FakeUnmapMemDesc;
    ops.query_geometry = &FakeQueryGeometry;
    ops.cache_clean = &FakeCacheClean;
    ops.get_phys_pages = &FakeGetPhysPages;
    ops.cache_inv_clean = &FakeCacheInvClean;
    ops.ctx = &g_f;
    return ops;
}

/* ------------------------------------------------------------------ *
 * 大缓冲（BSS，POD，零初始化）
 * ------------------------------------------------------------------ */
/* v148：4K 用例要 4096 x (2560 + 1080) 的源（约 14.22 MiB）与
 * 8298496 + 3840*1080 的目标（约 11.87 MiB）。两个 cap 一并抬到能装下 4K，
 * 其它用例只是用到更前面的一段，语义不变。 */
enum : UINT32 {
    kSrcCap = 16u * 1024u * 1024u,
    kDstCap = 13u * 1024u * 1024u
};

UINT8 g_src[kSrcCap];
UINT8 g_dst[kDstCap];

UINT8 Pat(UINT32 x, UINT32 row)
{
    return static_cast<UINT8>((x * 7u + row * 13u + 1u) & 0xFFu);
}

/* 把 buf 的前 stride * rows 字节按 Pat() 铺满（4K 用例要用同一套图案填 4096 的
 * 宽 stride，所以把"填到哪块内存"抽出来）。 */
void FillSourceInto(UINT8 *buf, UINT32 stride, UINT32 rows)
{
    for (UINT32 row = 0; row < rows; ++row) {
        for (UINT32 x = 0; x < stride; ++x) {
            buf[static_cast<UINT64>(row) * stride + x] = Pat(x, row);
        }
    }
}

/* 整块源按"全局行号"填充：Y 行 = r，UV 行 = src_y_scanlines + r。
 * 这样 UV 区基址 = stride*scanlines 的钳定关系也被隐式验证。 */
void FillSource(UINT32 stride, UINT32 scanlines, UINT32 uv_rows)
{
    FillSourceInto(g_src, stride, scanlines + uv_rows);
}

/* ------------------------------------------------------------------ *
 * 1. 序言校验
 * ------------------------------------------------------------------ */
void TestPrologue()
{
    const UINT8 ref[8] = { 0xf6, 0x57, 0xbd, 0xa9, 0xf4, 0x4f, 0x01, 0xa9 };
    UINT8 actual[8];
    for (UINT32 i = 0; i < 8u; ++i) {
        actual[i] = ref[i];
    }
    Check("prologue: 完全一致 -> TRUE", VerifyPrologueBytes(actual, ref) == true);

    Check("prologue: actual == null -> FALSE", VerifyPrologueBytes(nullptr, ref) == false);
    Check("prologue: expected == null -> FALSE", VerifyPrologueBytes(actual, nullptr) == false);

    /* 单 bit 翻转必须失败（fail-closed 的关键性质） */
    int bit_failures = 0;
    for (UINT32 i = 0; i < 8u; ++i) {
        for (UINT32 b = 0; b < 8u; ++b) {
            for (UINT32 k = 0; k < 8u; ++k) {
                actual[k] = ref[k];
            }
            actual[i] = static_cast<UINT8>(ref[i] ^ (1u << b));
            if (VerifyPrologueBytes(actual, ref) == false) {
                ++bit_failures;
            }
        }
    }
    CheckI32("prologue: 64 个单 bit 翻转全部失败", bit_failures, 64);

    /* 全 0 / 全 FF 也必须是失败（防止 memcmp 被写成恒真） */
    for (UINT32 k = 0; k < 8u; ++k) {
        actual[k] = 0x00u;
    }
    Check("prologue: 全 0 -> FALSE", VerifyPrologueBytes(actual, ref) == false);
    for (UINT32 k = 0; k < 8u; ++k) {
        actual[k] = 0xFFu;
    }
    Check("prologue: 全 FF -> FALSE", VerifyPrologueBytes(actual, ref) == false);
}

/* ------------------------------------------------------------------ *
 * 2. MapById
 * ------------------------------------------------------------------ */
void TestMapByIdSuccess()
{
    ResetFake();
    g_f.va = g_dst;
    g_f.size = 128u * 128u * 3u / 2u;
    g_f.alloc0 = 128u * 128u;
    g_f.alloc1 = 128u * 64u;
    g_f.off1 = 128u * 128u;

    SurfaceOps ops = MakeOps();
    SurfaceBridge bridge;
    CheckI32("init: ok", bridge.Init(&ops), kSurfaceOk);
    Check("init: IsReady", bridge.IsReady() == true);

    MappedSurface m;
    ZeroMappedSurface(&m);
    CheckI32("map: ok", bridge.MapById(0x2A2Au, nullptr, &m), kSurfaceOk);
    Check("map: valid", m.valid == true);
    Check("map: va", m.va == g_dst);
    Check("map: size", m.size == 128u * 128u * 3u / 2u);
    Check("map: id", m.surface_id == 0x2A2Au);
    Check("map: geometry", m.width == 128u && m.height == 128u);
    Check("map: plane_count", m.plane_count == 2u);
    Check("map: uv offset", m.planes[1].offset == 128u * 128u);
    CheckI32("map: lock 次数", g_f.locks, 1);
    CheckI32("map: unlock 次数", g_f.unlocks, 1);
    CheckI32("map: 仍在锁内?", g_f.lock_depth, 0);
    CheckI32("map: map 次数", g_f.map_calls, 1);

    CheckI32("unmap: ok", 0, 0);
    bridge.Unmap(&m);
    Check("unmap: 归零", m.valid == false && m.surface == nullptr && m.va == nullptr && m.size == 0u);
    CheckI32("unmap: unmap 回调", g_f.unmap_calls, 1);
    CheckI32("unmap: release 回调", g_f.releases, 1);
    Check("unmap: 零泄漏", NoLeaks());

    /* 幂等：第二次没有句柄可解，不应再回调 */
    bridge.Unmap(&m);
    CheckI32("unmap: 第二次不再回调", g_f.unmap_calls, 1);
    CheckI32("unmap: 第二次不再 release", g_f.releases, 1);
}

/* ------------------------------------------------------------------ *
 * 2b. MapById：1D raw-byte 码流 ring（v139 实机根因回归）
 * ------------------------------------------------------------------ */
void TestMapByIdRaw1DRing()
{
    /* 实机（iPadOS 17.7.11）：videocodecd 用 kIOSurfaceAllocSize 建 ring，随后
     * sel0 把它当 CreateDecodeDevice.ringSurfaceId 传下来。该 surface 没有任何
     * 2D 几何，只有 0x310000 字节 —— v138 把它当坏几何拒掉，sel0 回 -6。 */
    ResetFake();
    g_f.va = g_dst;
    g_f.size = 0x310000u;

    SurfaceOps ops = MakeOps();
    ops.query_geometry = &FakeQueryGeometryRaw1D;
    SurfaceBridge bridge;
    CheckI32("raw1d: init ok", bridge.Init(&ops), kSurfaceOk);

    MappedSurface m;
    ZeroMappedSurface(&m);
    CheckI32("raw1d: map ok", bridge.MapById(0x2A2Au, nullptr, &m), kSurfaceOk);
    Check("raw1d: valid", m.valid == true);
    Check("raw1d: size", m.size == 0x310000u);
    Check("raw1d: va", m.va != nullptr && m.va == g_dst);
    Check("raw1d: 几何全 0",
          m.width == 0u && m.height == 0u && m.plane_count == 0u &&
              m.planes[0].bytes_per_row == 0u);
    Check("raw1d: 映射中零泄漏", g_f.live_map == 1 && g_f.lock_depth == 0 && g_f.live_surface == 1);

    CheckI32("raw1d: MarkDirty ok", bridge.MarkDirty(&m), kSurfaceOk);
    CheckI32("raw1d: MarkDirty 成对加解锁", g_f.lock_depth, 0);
    CheckI32("raw1d: MarkDirty 两次 lock", g_f.locks, 2);

    /* 同一个 1D 几何交给 2D 像素消费者必须被安全拒掉（bpr == 0 < width） */
    CheckI32("raw1d: CopyIris2Nv12 -> 拒绝",
             CopyIris2Nv12ToSurface(g_src, 256u, 128u, 128u, 128u, 128u, &m, nullptr, nullptr),
             kSurfaceErrGeometry);

    bridge.Unmap(&m);
    Check("raw1d: unmap 归零",
          m.valid == false && m.va == nullptr && m.size == 0u && m.mem_map == nullptr);
    Check("raw1d: 零泄漏", NoLeaks() == true);

    /* 纯判定函数自身的边界（它是 KTrampolineQueryGeometry 的唯一真值） */
    MappedSurface g;
    ZeroMappedSurface(&g);
    g.size = 0x310000u;
    Check("geom: 1D raw + size>0 -> 可用", SurfaceGeometryUsable(&g) == true);
    g.size = 0u;
    Check("geom: 1D raw 但 size==0 -> 拒", SurfaceGeometryUsable(&g) == false);
    g.size = 0x310000u;
    g.width = 0x310000u;
    g.height = 1u;
    g.planes[0].bytes_per_row = 0x310000u;
    Check("geom: w=alloc,h=1,bpr=alloc -> 可用", SurfaceGeometryUsable(&g) == true);
    g.height = 0u;
    Check("geom: 有 width 但 height==0 -> 拒", SurfaceGeometryUsable(&g) == false);
    g.width = 128u;
    g.height = 128u;
    g.planes[0].bytes_per_row = 128u;
    g.plane_count = 2u;
    g.planes[1].bytes_per_row = 0u;
    Check("geom: 2 plane 但 uv bpr==0 -> 拒", SurfaceGeometryUsable(&g) == false);
    g.planes[1].bytes_per_row = 128u;
    Check("geom: 正常 2 plane -> 可用", SurfaceGeometryUsable(&g) == true);
    Check("geom: nullptr -> 拒", SurfaceGeometryUsable(nullptr) == false);
}

void TestMapByIdFailures()
{
    SurfaceOps ops = MakeOps();
    SurfaceBridge bridge;
    CheckI32("fail: init ok", bridge.Init(&ops), kSurfaceOk);

    /* (a) lookup 失败：不 lock、不 release */
    ResetFake();
    g_f.fail_lookup = 1;
    MappedSurface m;
    CheckI32("fail lookup: rc", bridge.MapById(0x2A2Au, nullptr, &m), kSurfaceErrLookup);
    Check("fail lookup: out 归零", m.valid == false && m.surface == nullptr);
    CheckI32("fail lookup: 无 lock", g_f.locks, 0);
    CheckI32("fail lookup: 无 release", g_f.releases, 0);
    Check("fail lookup: 零泄漏", NoLeaks());

    /* (b) lock 失败：release 一次，绝不 unlock */
    ResetFake();
    g_f.fail_lock = 1;
    CheckI32("fail lock: rc", bridge.MapById(0x2A2Au, nullptr, &m), kSurfaceErrLock);
    CheckI32("fail lock: release 一次", g_f.releases, 1);
    CheckI32("fail lock: 无 unlock", g_f.unlocks, 0);
    Check("fail lock: 零泄漏", NoLeaks());

    /* (c) mem_desc 为空：unlock + release */
    ResetFake();
    g_f.fail_memdesc = 1;
    g_f.va = g_dst;
    g_f.size = 256u;
    CheckI32("fail memdesc: rc", bridge.MapById(0x2A2Au, nullptr, &m), kSurfaceErrNoMemDesc);
    CheckI32("fail memdesc: unlock 一次", g_f.unlocks, 1);
    CheckI32("fail memdesc: release 一次", g_f.releases, 1);
    CheckI32("fail memdesc: 未 map", g_f.map_calls, 0);
    Check("fail memdesc: 零泄漏", NoLeaks());

    /* (d) map 失败：unlock + release，无 unmap（没有 map 句柄） */
    ResetFake();
    g_f.fail_map = 1;
    g_f.va = g_dst;
    g_f.size = 256u;
    CheckI32("fail map: rc", bridge.MapById(0x2A2Au, nullptr, &m), kSurfaceErrMap);
    CheckI32("fail map: unlock 一次", g_f.unlocks, 1);
    CheckI32("fail map: release 一次", g_f.releases, 1);
    CheckI32("fail map: 无 unmap", g_f.unmap_calls, 0);
    Check("fail map: 零泄漏", NoLeaks());

    /* (e) geometry 失败：unmap + unlock + release */
    ResetFake();
    g_f.fail_geometry = 1;
    g_f.va = g_dst;
    g_f.size = 256u;
    CheckI32("fail geom: rc", bridge.MapById(0x2A2Au, nullptr, &m), kSurfaceErrGeometry);
    CheckI32("fail geom: unmap 一次", g_f.unmap_calls, 1);
    CheckI32("fail geom: unlock 一次", g_f.unlocks, 1);
    CheckI32("fail geom: release 一次", g_f.releases, 1);
    Check("fail geom: out 归零", m.valid == false && m.surface == nullptr && m.mem_map == nullptr);
    Check("fail geom: 零泄漏", NoLeaks());

    /* (f) 最终 unlock 失败：unmap + release，返回 lock 错误且不 valid */
    ResetFake();
    g_f.fail_unlock = 1;
    g_f.va = g_dst;
    g_f.size = 128u * 128u * 3u / 2u;
    CheckI32("fail unlock: rc", bridge.MapById(0x2A2Au, nullptr, &m), kSurfaceErrLock);
    CheckI32("fail unlock: unmap 一次", g_f.unmap_calls, 1);
    CheckI32("fail unlock: release 一次", g_f.releases, 1);
    Check("fail unlock: 不 valid", m.valid == false);
    Check("fail unlock: 零泄漏", NoLeaks());

    /* (g) id 不匹配 = lookup 失败 */
    ResetFake();
    g_f.va = g_dst;
    g_f.size = 256u;
    CheckI32("fail id: rc", bridge.MapById(0x9999u, nullptr, &m), kSurfaceErrLookup);
    Check("fail id: 零泄漏", NoLeaks());
}

void TestInitRejects()
{
    SurfaceOps ops = MakeOps();
    SurfaceBridge bridge;
    CheckI32("init: null ops", bridge.Init(nullptr), kSurfaceErrInvalidArg);
    Check("init: 未就绪", bridge.IsReady() == false);

    SurfaceOps partial = ops;
    partial.device_unlock = nullptr;
    CheckI32("init: 缺 device_unlock", bridge.Init(&partial), kSurfaceErrInvalidArg);

    /* 未 Init 的 bridge 必须拒绝一切动作 */
    MappedSurface m;
    ZeroMappedSurface(&m);
    CheckI32("init: 未 init 就 MapById", bridge.MapById(1u, nullptr, &m), kSurfaceErrInvalidArg);
    CheckI32("init: 未 init 就 MarkDirty", bridge.MarkDirty(&m), kSurfaceErrInvalidArg);
    bridge.Unmap(&m);   /* 不崩、不回调 */
    Check("init: 未 init Unmap 保持归零", m.surface == nullptr);
}

/* ------------------------------------------------------------------ *
 * 3. MarkDirty
 * ------------------------------------------------------------------ */
void TestMarkDirty()
{
    ResetFake();
    g_f.va = g_dst;
    g_f.size = 128u * 128u * 3u / 2u;

    SurfaceOps ops = MakeOps();
    SurfaceBridge bridge;
    (VOID)bridge.Init(&ops);

    MappedSurface m;
    CheckI32("dirty: map", bridge.MapById(0x2A2Au, nullptr, &m), kSurfaceOk);
    const int locks_before = g_f.locks;
    const int unlocks_before = g_f.unlocks;

    CheckI32("dirty: 第一次", bridge.MarkDirty(&m), kSurfaceOk);
    CheckI32("dirty: 第二次", bridge.MarkDirty(&m), kSurfaceOk);
    CheckI32("dirty: lock +2", g_f.locks, locks_before + 2);
    CheckI32("dirty: unlock +2", g_f.unlocks, unlocks_before + 2);
    CheckI32("dirty: 不残留锁", g_f.lock_depth, 0);

    /* 拒绝：空 / 未 valid / 无 surface */
    CheckI32("dirty: null", bridge.MarkDirty(nullptr), kSurfaceErrInvalidArg);

    MappedSurface bad;
    ZeroMappedSurface(&bad);
    CheckI32("dirty: 未 valid", bridge.MarkDirty(&bad), kSurfaceErrInvalidArg);

    bad.valid = true;
    bad.surface = nullptr;
    CheckI32("dirty: 无 surface", bridge.MarkDirty(&bad), kSurfaceErrInvalidArg);
    CheckI32("dirty: 拒绝时不 lock", g_f.locks, locks_before + 2);

    /* lock 失败 -> 不调用 unlock */
    g_f.fail_lock = 1;
    const int u_before = g_f.unlocks;
    CheckI32("dirty: lock 失败", bridge.MarkDirty(&m), kSurfaceErrLock);
    CheckI32("dirty: lock 失败不 unlock", g_f.unlocks, u_before);
    g_f.fail_lock = 0;

    bridge.Unmap(&m);
    Check("dirty: 零泄漏", NoLeaks());
}

/* ------------------------------------------------------------------ *
 * 4. NV12 拷贝
 * ------------------------------------------------------------------ */
void TestCopy128Tight()
{
    const UINT32 w = 128u;
    const UINT32 h = 128u;
    const UINT32 stride = 512u;
    const UINT32 scanlines = 512u;
    const UINT32 uv_rows = h / 2u;

    ResetFake();
    FillSource(stride, scanlines, uv_rows);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = w * h * 3u / 2u;
    m.width = w;
    m.height = h;
    m.pixel_format = 0x34323076u;
    m.plane_count = 2u;
    m.planes[0].width = w;
    m.planes[0].height = h;
    m.planes[0].bytes_per_row = 128u;   /* tight */
    m.planes[0].offset = 0u;
    m.planes[0].alloc_size = 128u * 128u;
    m.planes[1].width = w;
    m.planes[1].height = uv_rows;
    m.planes[1].bytes_per_row = 128u;
    m.planes[1].offset = 128u * 128u;
    m.planes[1].alloc_size = 128u * 64u;

    for (UINT32 i = 0; i < m.size; ++i) {
        g_dst[i] = 0xAAu;
    }
    g_clean_n = 0;

    const UINT32 src_size = stride * (scanlines + uv_rows);
    CheckI32("copy128 tight: rc",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m,
                                    &FakeCacheClean, nullptr),
             kSurfaceOk);

    /* Y 逐字节 */
    UINT32 bad = 0;
    for (UINT32 r = 0; r < h; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[r * 128u + x] != Pat(x, r)) {
                ++bad;
            }
        }
    }
    CheckI32("copy128 tight: Y 逐字节", bad, 0);

    /* UV 逐字节（源行号 = scanlines + r） */
    bad = 0;
    for (UINT32 r = 0; r < uv_rows; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[128u * 128u + r * 128u + x] != Pat(x, scanlines + r)) {
                ++bad;
            }
        }
    }
    CheckI32("copy128 tight: UV 逐字节", bad, 0);

    /* cache_clean 精确范围 */
    CheckI32("copy128 tight: clean 调用 2 次", g_clean_n, 2);
    Check("copy128 tight: clean Y 起点", g_clean[0].va == g_dst);
    Check("copy128 tight: clean Y 长度", g_clean[0].len == (h - 1u) * 128u + w);
    Check("copy128 tight: clean UV 起点", g_clean[1].va == g_dst + 128u * 128u);
    Check("copy128 tight: clean UV 长度", g_clean[1].len == (uv_rows - 1u) * 128u + w);
}

void TestCopy128Padded()
{
    const UINT32 w = 128u;
    const UINT32 h = 128u;
    const UINT32 stride = 512u;
    const UINT32 scanlines = 512u;
    const UINT32 uv_rows = h / 2u;
    const UINT32 bpr = 192u;   /* padded：行尾 64 字节必须不动 */
    const UINT32 y_off = 0u;
    const UINT32 uv_off = bpr * h;

    ResetFake();
    FillSource(stride, scanlines, uv_rows);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = bpr * h + bpr * uv_rows;
    m.width = w;
    m.height = h;
    m.plane_count = 2u;
    m.planes[0].width = w;
    m.planes[0].height = h;
    m.planes[0].bytes_per_row = bpr;
    m.planes[0].offset = y_off;
    m.planes[0].alloc_size = bpr * h;
    m.planes[1].width = w;
    m.planes[1].height = uv_rows;
    m.planes[1].bytes_per_row = bpr;
    m.planes[1].offset = uv_off;
    m.planes[1].alloc_size = bpr * uv_rows;

    for (UINT32 i = 0; i < m.size; ++i) {
        g_dst[i] = 0xAAu;
    }
    g_clean_n = 0;

    const UINT32 src_size = stride * (scanlines + uv_rows);
    CheckI32("copy128 padded: rc",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m,
                                    &FakeCacheClean, nullptr),
             kSurfaceOk);

    UINT32 bad = 0;
    UINT32 padding_intact = 0;
    for (UINT32 r = 0; r < h; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[y_off + r * bpr + x] != Pat(x, r)) {
                ++bad;
            }
        }
        for (UINT32 x = w; x < bpr; ++x) {
            if (g_dst[y_off + r * bpr + x] == 0xAAu) {
                ++padding_intact;
            }
        }
    }
    CheckI32("copy128 padded: Y 逐字节", bad, 0);
    CheckI32("copy128 padded: 行尾 padding 未被写", padding_intact, (bpr - w) * h);

    bad = 0;
    for (UINT32 r = 0; r < uv_rows; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[uv_off + r * bpr + x] != Pat(x, scanlines + r)) {
                ++bad;
            }
        }
    }
    CheckI32("copy128 padded: UV 逐字节", bad, 0);

    CheckI32("copy128 padded: clean 2 次", g_clean_n, 2);
    Check("copy128 padded: clean Y 长度", g_clean[0].len == (h - 1u) * bpr + w);
    Check("copy128 padded: clean UV 起点", g_clean[1].va == g_dst + uv_off);
    Check("copy128 padded: clean UV 长度", g_clean[1].len == (uv_rows - 1u) * bpr + w);
}

void TestCopy1920x1080()
{
    const UINT32 w = 1920u;
    const UINT32 h = 1080u;
    const UINT32 stride = 2048u;      /* ALIGN(1920,512) */
    const UINT32 scanlines = 1536u;   /* ALIGN(1080,512) */
    const UINT32 uv_rows = 540u;
    const UINT32 y_bytes = stride * scanlines;

    ResetFake();
    FillSource(stride, scanlines, uv_rows);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = w * h * 3u / 2u;
    m.width = w;
    m.height = h;
    m.plane_count = 2u;
    m.planes[0].bytes_per_row = w;
    m.planes[0].offset = 0u;
    m.planes[0].alloc_size = w * h;
    m.planes[1].bytes_per_row = w;
    m.planes[1].offset = w * h;
    m.planes[1].alloc_size = w * uv_rows;

    g_clean_n = 0;
    const UINT32 src_size = y_bytes + uv_rows * stride;
    CheckI32("copy1080p: rc",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m,
                                    &FakeCacheClean, nullptr),
             kSurfaceOk);

    /* 抽检 4 条 Y 行 + 3 条 UV 行的首/中/尾 */
    const UINT32 y_rows[4] = { 0u, 1u, 539u, 1079u };
    UINT32 bad = 0;
    for (UINT32 i = 0; i < 4u; ++i) {
        const UINT32 r = y_rows[i];
        const UINT32 xs[3] = { 0u, 959u, 1919u };
        for (UINT32 k = 0; k < 3u; ++k) {
            if (g_dst[r * w + xs[k]] != Pat(xs[k], r)) {
                ++bad;
            }
        }
    }
    const UINT32 uv_rows_probe[3] = { 0u, 1u, 539u };
    for (UINT32 i = 0; i < 3u; ++i) {
        const UINT32 r = uv_rows_probe[i];
        const UINT32 xs[3] = { 0u, 960u, 1919u };
        for (UINT32 k = 0; k < 3u; ++k) {
            if (g_dst[w * h + r * w + xs[k]] != Pat(xs[k], scanlines + r)) {
                ++bad;
            }
        }
    }
    CheckI32("copy1080p: 抽检逐 byte", bad, 0);

    /* 全量 CRC 式累加（防止抽检漏掉行错位） */
    UINT32 sum = 0u;
    UINT32 sum_want = 0u;
    for (UINT32 r = 0; r < h; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            sum = (sum * 31u + g_dst[r * w + x]) & 0xFFFFFFFFu;
            sum_want = (sum_want * 31u + Pat(x, r)) & 0xFFFFFFFFu;
        }
    }
    for (UINT32 r = 0; r < uv_rows; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            sum = (sum * 31u + g_dst[w * h + r * w + x]) & 0xFFFFFFFFu;
            sum_want = (sum_want * 31u + Pat(x, scanlines + r)) & 0xFFFFFFFFu;
        }
    }
    CheckI32("copy1080p: 全量滚动校验", (INT32)sum, (INT32)sum_want);

    CheckI32("copy1080p: clean 2 次", g_clean_n, 2);
    Check("copy1080p: clean Y 长度", g_clean[0].len == (h - 1u) * w + w);
    Check("copy1080p: clean UV 起点", g_clean[1].va == g_dst + w * h);
    Check("copy1080p: clean UV 长度", g_clean[1].len == (uv_rows - 1u) * w + w);
}

void TestCopyPackedSinglePlane()
{
    const UINT32 w = 64u;
    const UINT32 h = 64u;
    const UINT32 stride = 512u;       /* 源仍是 512 对齐 */
    const UINT32 scanlines = 512u;
    const UINT32 uv_rows = 32u;
    const UINT32 bpr = 64u;

    ResetFake();
    FillSource(stride, scanlines, uv_rows);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = bpr * h + bpr * uv_rows;   /* packed：UV 紧接 Y */
    m.width = w;
    m.height = h;
    m.plane_count = 0u;                 /* 单 plane packed 回退 */
    m.planes[0].bytes_per_row = bpr;
    m.planes[0].offset = 0u;
    m.planes[0].alloc_size = 0u;        /* 未知 -> 用 size 边界 */

    for (UINT32 i = 0; i < m.size; ++i) {
        g_dst[i] = 0x55u;
    }
    g_clean_n = 0;

    const UINT32 src_size = stride * (scanlines + uv_rows);
    CheckI32("copy packed: rc",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m,
                                    &FakeCacheClean, nullptr),
             kSurfaceOk);

    const UINT32 uv_off = bpr * h;   /* 回退公式：y_bpr * height */
    UINT32 bad = 0;
    for (UINT32 r = 0; r < h; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[r * bpr + x] != Pat(x, r)) {
                ++bad;
            }
        }
    }
    for (UINT32 r = 0; r < uv_rows; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[uv_off + r * bpr + x] != Pat(x, scanlines + r)) {
                ++bad;
            }
        }
    }
    CheckI32("copy packed: 逐字节", bad, 0);
    Check("copy packed: clean UV 起点 = y_bpr*height", g_clean[1].va == g_dst + uv_off);
}

/* ------------------------------------------------------------------ *
 * 5b. v142：iPadOS 真实几何的两个"看起来像越界、其实是正常值"的回归
 * ------------------------------------------------------------------ */

/* 实测：`plane[1].offset + plane[1].alloc_size > dst->size` 在 iPadOS 上是**正常**的
 * （AppleD5500.kext 从不读 G2；[plane+0x28] 可能页对齐、甚至等于整个分配大小）。
 * 只要真实像素行落在 dst->size 内就必须拷成功，且逐字节正确；像素行真越界才拒绝。 */
void TestCopyPlaneAllocBeyondSize()
{
    const UINT32 w = 128u;
    const UINT32 h = 128u;
    const UINT32 stride = 512u;
    const UINT32 scanlines = 512u;
    const UINT32 uv_rows = h / 2u;
    const UINT32 y_bytes = 128u * 128u;          /* tight bpr == w */
    const UINT32 total = 128u * 128u * 3u / 2u;

    ResetFake();
    FillSource(stride, scanlines, uv_rows);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = total;
    m.pixel_format = 0x34323076u;
    m.plane_count = 2u;
    m.planes[0].width = w;
    m.planes[0].height = h;
    m.planes[0].bytes_per_row = 128u;
    m.planes[0].offset = 0u;
    m.planes[0].alloc_size = y_bytes;
    m.planes[1].width = w;
    m.planes[1].height = uv_rows;
    m.planes[1].bytes_per_row = 128u;
    m.planes[1].offset = y_bytes;
    m.planes[1].alloc_size = total;              /* off + alloc = 2*total > total：越界 */

    for (UINT32 i = 0; i < total + 64u; ++i) {
        g_dst[i] = 0xAAu;
    }
    g_clean_n = 0;

    const UINT32 src_size = stride * (scanlines + uv_rows);
    CheckI32("plane alloc > size: 像素行装得下 -> 拷成功",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m,
                                    &FakeCacheClean, nullptr),
             kSurfaceOk);

    UINT32 bad = 0;
    for (UINT32 r = 0; r < h; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[r * 128u + x] != Pat(x, r)) {
                ++bad;
            }
        }
    }
    for (UINT32 r = 0; r < uv_rows; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[y_bytes + r * 128u + x] != Pat(x, scanlines + r)) {
                ++bad;
            }
        }
    }
    CheckI32("plane alloc > size: 逐字节", bad, 0);

    UINT32 intact = 0;
    for (UINT32 i = total; i < total + 64u; ++i) {
        if (g_dst[i] == 0xAAu) {
            ++intact;
        }
    }
    CheckI32("plane alloc > size: 映射末尾之后未被写", intact, 64);

    /* 真实像素行越界：size 差 1 字节 -> 仍然严格拒绝（钳位不会放松像素边界） */
    MappedSurface trunc = m;
    trunc.size = total - 1u;
    CheckI32("plane alloc > size: 像素行越界 -> 拒绝",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &trunc, nullptr,
                                    nullptr),
             kSurfaceErrBounds);

    /* plane 起点已经落在映射之外 -> 拒绝 */
    MappedSurface past = m;
    past.planes[1].offset = total;
    CheckI32("plane offset >= size -> 拒绝",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &past, nullptr,
                                    nullptr),
             kSurfaceErrBounds);
}

/* v142 实测：解码输出是宏块补齐的 1920x1088（IRIS2 scanlines=1536），而 IOSurface 是裁剪后的
 * 1920x1080。必须只拷 1080 行 Y + 540 行 UV，且不越过 dst->size 一个字节。
 * 这里同时让 plane[1].alloc 等于整个分配大小（页对齐的真实形状），并把 src_size 卡在
 * "540 行 UV 刚好够"的精确值上 —— 若仍按 544 行算需求，源边界检查就会先失败。 */
void TestCopy1088MacroblockIntoSlightlySmaller()
{
    const UINT32 w = 1920u;
    const UINT32 h_dec = 1088u;
    const UINT32 h_surf = 1080u;
    const UINT32 stride = 2048u;
    const UINT32 scanlines = 1536u;
    const UINT32 uv_rows_src = h_dec / 2u;   /* 544：源里真实存在的 UV 行 */
    const UINT32 uv_rows = h_surf / 2u;      /* 540：真正要拷的 UV 行 */
    const UINT32 y_bytes = w * h_surf;
    const UINT32 total = y_bytes + w * uv_rows;

    ResetFake();
    FillSource(stride, scanlines, uv_rows_src);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = total;
    m.pixel_format = 0x34323076u;
    m.plane_count = 2u;
    m.planes[0].width = w;
    m.planes[0].height = h_surf;
    m.planes[0].bytes_per_row = w;
    m.planes[0].offset = 0u;
    m.planes[0].alloc_size = y_bytes;
    m.planes[1].width = w;
    m.planes[1].height = uv_rows;
    m.planes[1].bytes_per_row = w;
    m.planes[1].offset = y_bytes;
    m.planes[1].alloc_size = total;          /* 页对齐形状：off + alloc > size */

    for (UINT32 i = 0; i < total + 64u; ++i) {
        g_dst[i] = 0xAAu;
    }
    g_clean_n = 0;

    /* 精确需求：Y 全区 + (540-1) 个 stride + 最后一行的 width */
    const UINT32 src_need = stride * scanlines + (uv_rows - 1u) * stride + w;
    CheckI32("copy 1088->1080: rc",
             CopyIris2Nv12ToSurface(g_src, src_need, stride, scanlines, w, h_dec, &m,
                                    &FakeCacheClean, nullptr),
             kSurfaceOk);

    UINT32 bad = 0;
    for (UINT32 r = 0; r < h_surf; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[r * w + x] != Pat(x, r)) {
                ++bad;
            }
        }
    }
    CheckI32("copy 1088->1080: 1080 行 Y 逐字节", bad, 0);

    bad = 0;
    for (UINT32 r = 0; r < uv_rows; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[y_bytes + r * w + x] != Pat(x, scanlines + r)) {
                ++bad;
            }
        }
    }
    CheckI32("copy 1088->1080: 540 行 UV 逐字节", bad, 0);

    UINT32 intact = 0;
    for (UINT32 i = total; i < total + 64u; ++i) {
        if (g_dst[i] == 0xAAu) {
            ++intact;
        }
    }
    CheckI32("copy 1088->1080: 没有写越过 dst->size", intact, 64);

    CheckI32("copy 1088->1080: clean 2 次", g_clean_n, 2);
    Check("copy 1088->1080: clean Y 长度按 1080 行", g_clean[0].len == (h_surf - 1u) * w + w);
    Check("copy 1088->1080: clean UV 长度按 540 行", g_clean[1].len == (uv_rows - 1u) * w + w);
}

void TestCopyRejects()
{
    const UINT32 w = 128u;
    const UINT32 h = 128u;
    const UINT32 stride = 512u;
    const UINT32 scanlines = 512u;
    const UINT32 uv_rows = 64u;

    MappedSurface good;
    ZeroMappedSurface(&good);
    good.valid = true;
    good.va = g_dst;
    good.size = 128u * 128u * 3u / 2u;
    good.plane_count = 2u;
    good.planes[0].bytes_per_row = 128u;
    good.planes[0].alloc_size = 128u * 128u;
    good.planes[1].bytes_per_row = 128u;
    good.planes[1].offset = 128u * 128u;
    good.planes[1].alloc_size = 128u * 64u;

    const UINT32 src_size = stride * (scanlines + uv_rows);

    /* 空 / 非法参数 */
    CheckI32("reject: dst null",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, nullptr,
                                    nullptr, nullptr),
             kSurfaceErrInvalidArg);

    MappedSurface bad = good;
    bad.valid = false;
    CheckI32("reject: 未 valid",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &bad, nullptr,
                                    nullptr),
             kSurfaceErrInvalidArg);

    bad = good;
    bad.va = nullptr;
    CheckI32("reject: va null",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &bad, nullptr,
                                    nullptr),
             kSurfaceErrInvalidArg);

    CheckI32("reject: src null",
             CopyIris2Nv12ToSurface(nullptr, src_size, stride, scanlines, w, h, &good, nullptr,
                                    nullptr),
             kSurfaceErrInvalidArg);

    /* 奇数 / 过小尺寸 */
    CheckI32("reject: 奇数宽",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, 127u, h, &good, nullptr,
                                    nullptr),
             kSurfaceErrInvalidArg);
    CheckI32("reject: 奇数高",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, 127u, &good, nullptr,
                                    nullptr),
             kSurfaceErrInvalidArg);
    CheckI32("reject: 宽 < 2",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, 0u, h, &good, nullptr,
                                    nullptr),
             kSurfaceErrInvalidArg);
    CheckI32("reject: 高 < 2",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, 0u, &good, nullptr,
                                    nullptr),
             kSurfaceErrInvalidArg);

    /* 源几何自相矛盾 */
    CheckI32("reject: src stride < width",
             CopyIris2Nv12ToSurface(g_src, src_size, 64u, scanlines, w, h, &good, nullptr, nullptr),
             kSurfaceErrInvalidArg);
    CheckI32("reject: src scanlines < height",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, 64u, w, h, &good, nullptr, nullptr),
             kSurfaceErrInvalidArg);

    /* 源截断：真正的需求长度是 Y 全域 + (uv_rows-1) 个整 stride + 最后一行的 width
     * （最后一行不需要整 stride），所以按这个精确值前后各测一次。 */
    const UINT32 src_need = stride * scanlines + (uv_rows - 1u) * stride + w;
    Check("reject: 精确需求 < 整块", src_need < src_size);
    CheckI32("reject: 源刚好够用",
             CopyIris2Nv12ToSurface(g_src, src_need, stride, scanlines, w, h, &good, nullptr,
                                    nullptr),
             kSurfaceOk);
    CheckI32("reject: 源截断 1 字节",
             CopyIris2Nv12ToSurface(g_src, src_need - 1u, stride, scanlines, w, h, &good, nullptr,
                                    nullptr),
             kSurfaceErrBounds);
    CheckI32("reject: 源截断整整一行",
             CopyIris2Nv12ToSurface(g_src, src_need - stride, stride, scanlines, w, h, &good,
                                    nullptr, nullptr),
             kSurfaceErrBounds);

    /* 目标截断：size 差 1 字节 */
    bad = good;
    bad.size = 128u * 128u + 128u * 63u - 1u;
    CheckI32("reject: 目标 size 截断",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &bad, nullptr,
                                    nullptr),
             kSurfaceErrBounds);

    /* 目标 plane alloc 截断（size 足够，但 plane1 的 alloc 不够） */
    bad = good;
    bad.size = 128u * 128u * 3u / 2u;
    bad.planes[1].alloc_size = 128u * 63u;
    CheckI32("reject: plane1 alloc 截断",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &bad, nullptr,
                                    nullptr),
             kSurfaceErrBounds);

    /* 目标 bpr 为 0 / 小于 width */
    bad = good;
    bad.planes[0].bytes_per_row = 0u;
    CheckI32("reject: y bpr == 0",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &bad, nullptr,
                                    nullptr),
             kSurfaceErrGeometry);

    bad = good;
    bad.planes[1].bytes_per_row = 64u;
    bad.planes[1].offset = 128u * 128u;
    CheckI32("reject: uv bpr < width",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &bad, nullptr,
                                    nullptr),
             kSurfaceErrGeometry);

    /* cache_clean 为空是合法的（不是错误） */
    CheckI32("reject: cache_clean 可空",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &good, nullptr,
                                    nullptr),
             kSurfaceOk);
}


/* ------------------------------------------------------------------ *
 * 7. v144：O(1) 像素格式分派
 * ------------------------------------------------------------------ *
 * v143 实机（iPadOS 21H461）：'L008'（0x4C303038，单平面 8bit luma）被当成
 * "plane_count < 2 的 packed NV12"，走完整套 2-plane 检查后回一个笼统的 rc=-9
 * （kSurfaceErrBounds）。下面把"分派"和"每种格式自己的边界"分别钉死：
 *   7a 纯分派函数（每个 FourCC x plane_count）
 *   7b 'L008' 实机几何（pl=0、1280x720、bpr=1280、size=925696）：只写 Y
 *   7c 'L008' planes[0].w/h == 0 时回退 dst->width/height
 *   7d 'L008' 1920x1088 -> 1920x1080 裁剪
 *   7e 'L008' 越界/截断 -> kSurfaceErrBounds（不是 -10）
 *   7f 'x420'/'xf20'/'BGRA'/'x422' -> kSurfaceErrUnsupportedFmt（不是 -9）
 * ------------------------------------------------------------------ */

void TestClassifySurfaceFormat()
{
    /* 常量本身的位模式（FourCC 打错一个字节就会全盘失配） */
    Check("fmt: '420v' == 0x34323076", kPixelFmt420v == 0x34323076u);
    Check("fmt: '420f' == 0x34323066", kPixelFmt420f == 0x34323066u);
    Check("fmt: 'L008' == 0x4C303038", kPixelFmtL008 == 0x4C303038u);
    Check("fmt: 'x420' == 0x78343230", kPixelFmtX420 == 0x78343230u);
    Check("fmt: 'xf20' == 0x78663230", kPixelFmtXf20 == 0x78663230u);
    Check("fmt: 历史别名 == '420v'", kSurfaceNv12PixelFormat == kPixelFmt420v);

    /* '420v' / '420f'：8bit 双平面 NV12，必须真有 UV plane */
    CheckI32("fmt 420v pl=2", static_cast<INT32>(ClassifySurfaceFormat(kPixelFmt420v, 2u)),
             static_cast<INT32>(kSurfaceCopyNv12BiPlanar));
    CheckI32("fmt 420f pl=2", static_cast<INT32>(ClassifySurfaceFormat(kPixelFmt420f, 2u)),
             static_cast<INT32>(kSurfaceCopyNv12BiPlanar));
    CheckI32("fmt 420v pl=3", static_cast<INT32>(ClassifySurfaceFormat(kPixelFmt420v, 3u)),
             static_cast<INT32>(kSurfaceCopyNv12BiPlanar));
    CheckI32("fmt 420v pl=1 -> unsupported",
             static_cast<INT32>(ClassifySurfaceFormat(kPixelFmt420v, 1u)),
             static_cast<INT32>(kSurfaceCopyUnsupported));
    CheckI32("fmt 420v pl=0 -> unsupported",
             static_cast<INT32>(ClassifySurfaceFormat(kPixelFmt420v, 0u)),
             static_cast<INT32>(kSurfaceCopyUnsupported));
    CheckI32("fmt 420f pl=1 -> unsupported",
             static_cast<INT32>(ClassifySurfaceFormat(kPixelFmt420f, 1u)),
             static_cast<INT32>(kSurfaceCopyUnsupported));

    /* 'L008'：实机 pl=0，少数构建 pl=1；pl>=2 与"只有 Y"自相矛盾 */
    CheckI32("fmt L008 pl=0", static_cast<INT32>(ClassifySurfaceFormat(kPixelFmtL008, 0u)),
             static_cast<INT32>(kSurfaceCopyLumaOnly8));
    CheckI32("fmt L008 pl=1", static_cast<INT32>(ClassifySurfaceFormat(kPixelFmtL008, 1u)),
             static_cast<INT32>(kSurfaceCopyLumaOnly8));
    CheckI32("fmt L008 pl=2 -> unsupported",
             static_cast<INT32>(ClassifySurfaceFormat(kPixelFmtL008, 2u)),
             static_cast<INT32>(kSurfaceCopyUnsupported));

    /* 'x420' / 'xf20'：10bit 双平面 P010，本版只有 M3 槽位 */
    CheckI32("fmt x420 pl=2 -> P010", static_cast<INT32>(ClassifySurfaceFormat(kPixelFmtX420, 2u)),
             static_cast<INT32>(kSurfaceCopyP010BiPlanar));
    CheckI32("fmt xf20 pl=2 -> P010", static_cast<INT32>(ClassifySurfaceFormat(kPixelFmtXf20, 2u)),
             static_cast<INT32>(kSurfaceCopyP010BiPlanar));
    CheckI32("fmt x420 pl=1 -> unsupported",
             static_cast<INT32>(ClassifySurfaceFormat(kPixelFmtX420, 1u)),
             static_cast<INT32>(kSurfaceCopyUnsupported));
    CheckI32("fmt xf20 pl=0 -> unsupported",
             static_cast<INT32>(ClassifySurfaceFormat(kPixelFmtXf20, 0u)),
             static_cast<INT32>(kSurfaceCopyUnsupported));

    /* 0 = 旧版合成/mock 几何（不填 pixel_format）：仍走 NV12，含 packed 回退 */
    CheckI32("fmt 0 pl=2 -> NV12", static_cast<INT32>(ClassifySurfaceFormat(0u, 2u)),
             static_cast<INT32>(kSurfaceCopyNv12BiPlanar));
    CheckI32("fmt 0 pl=0 -> NV12(packed)", static_cast<INT32>(ClassifySurfaceFormat(0u, 0u)),
             static_cast<INT32>(kSurfaceCopyNv12BiPlanar));
    CheckI32("fmt 0 pl=1 -> NV12(packed)", static_cast<INT32>(ClassifySurfaceFormat(0u, 1u)),
             static_cast<INT32>(kSurfaceCopyNv12BiPlanar));

    /* 真未知格式：绝不悄悄回落 NV12 */
    CheckI32("fmt BGRA pl=2 -> unsupported",
             static_cast<INT32>(ClassifySurfaceFormat(0x42475241u, 2u)),
             static_cast<INT32>(kSurfaceCopyUnsupported));
    CheckI32("fmt BGRA pl=0 -> unsupported",
             static_cast<INT32>(ClassifySurfaceFormat(0x42475241u, 0u)),
             static_cast<INT32>(kSurfaceCopyUnsupported));
    CheckI32("fmt x422 -> unsupported", static_cast<INT32>(ClassifySurfaceFormat(0x78343232u, 2u)),
             static_cast<INT32>(kSurfaceCopyUnsupported));
    CheckI32("fmt ~0u -> unsupported", static_cast<INT32>(ClassifySurfaceFormat(~0u, 2u)),
             static_cast<INT32>(kSurfaceCopyUnsupported));

    /* 新错误码不得与既有值撞车 */
    Check("fmt: -10 != -9", kSurfaceErrUnsupportedFmt != kSurfaceErrBounds);
}

/* 7b：实机几何（21H461 日志）：
 *   fmt=0x4c303038 pl=0 sz=925696 w=1280 h=720 p0=(off=0 bpr=1280 sz=925696)
 * 目标只允许写 Y 平面（1280x720 = 921600 字节），其后（含 4096 字节页尾）一个都不许动。 */
void TestCopyL008LiveGeometry()
{
    const UINT32 w = 1280u;
    const UINT32 h = 720u;
    const UINT32 stride = 1536u;      /* ALIGN(1280,512)：源仍是 IRIS2 的行宽 */
    const UINT32 scanlines = 1024u;   /* ALIGN(720,512) */
    const UINT32 bpr = 1280u;
    const UINT32 y_bytes = w * h;     /* 921600 */
    const UINT32 total = 925696u;     /* 实机映射长度（页对齐，多出 4096） */

    ResetFake();
    FillSource(stride, scanlines, 0u);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = total;
    m.pixel_format = kPixelFmtL008;
    m.plane_count = 0u;               /* 实机：pl=0 但 planes[0] 有 bpr/offset */
    m.width = w;
    m.height = h;
    m.planes[0].width = w;
    m.planes[0].height = h;
    m.planes[0].bytes_per_row = bpr;
    m.planes[0].offset = 0u;
    m.planes[0].alloc_size = total;

    for (UINT32 i = 0; i < total + 64u; ++i) {
        g_dst[i] = 0xAAu;
    }
    g_clean_n = 0;

    CheckI32("L008 1280x720: rc",
             CopyIris2Nv12ToSurface(g_src, stride * scanlines, stride, scanlines, w, h, &m,
                                    &FakeCacheClean, nullptr),
             kSurfaceOk);

    UINT32 bad = 0;
    for (UINT32 r = 0; r < h; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[r * bpr + x] != Pat(x, r)) {
                ++bad;
            }
        }
    }
    CheckI32("L008 1280x720: Y 逐字节", bad, 0);

    UINT32 intact = 0;
    for (UINT32 i = y_bytes; i < total + 64u; ++i) {
        if (g_dst[i] == 0xAAu) {
            ++intact;
        }
    }
    CheckI32("L008 1280x720: Y 之后（含页尾）未被写", intact, (total + 64u) - y_bytes);

    CheckI32("L008 1280x720: clean 只 1 次", g_clean_n, 1);
    Check("L008 1280x720: clean Y 起点", g_clean[0].va == g_dst);
    Check("L008 1280x720: clean Y 长度", g_clean[0].len == y_bytes);
}

/* 7c：planes[0].width/height 为 0 的构建 —— 必须回退 dst->width / dst->height，
 * 否则 copy_w/copy_h 会先被裁成 0 并被判成 kSurfaceErrGeometry。 */
void TestCopyL008PlaneWHZeroFallback()
{
    const UINT32 w = 256u;
    const UINT32 h = 128u;
    const UINT32 stride = 512u;
    const UINT32 scanlines = 512u;
    const UINT32 bpr = 256u;

    ResetFake();
    FillSource(stride, scanlines, 0u);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = w * h + 512u;
    m.pixel_format = kPixelFmtL008;
    m.plane_count = 0u;
    m.width = w;
    m.height = h;
    m.planes[0].width = 0u;           /* 某些构建不填 plane 的 w/h */
    m.planes[0].height = 0u;
    m.planes[0].bytes_per_row = bpr;
    m.planes[0].offset = 0u;
    m.planes[0].alloc_size = w * h;

    g_clean_n = 0;
    CheckI32("L008 plane w/h == 0: 回退顶层 w/h -> ok",
             CopyIris2Nv12ToSurface(g_src, stride * scanlines, stride, scanlines, w, h, &m,
                                    &FakeCacheClean, nullptr),
             kSurfaceOk);

    UINT32 bad = 0;
    for (UINT32 r = 0; r < h; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[r * bpr + x] != Pat(x, r)) {
                ++bad;
            }
        }
    }
    CheckI32("L008 plane w/h == 0: Y 逐字节", bad, 0);
    CheckI32("L008 plane w/h == 0: clean 1 次", g_clean_n, 1);
}

/* 7d：解码 1088（宏块补齐）-> 目标 1080（裁剪后）。只许写 1080 行 + 页尾不许动；
 * 源侧精确需求也按 1080 行算（多算一行就会在 src_size 卡边界）。 */
void TestCopyL008Crop1088To1080()
{
    const UINT32 w = 1920u;
    const UINT32 h_dec = 1088u;
    const UINT32 h_surf = 1080u;
    const UINT32 stride = 2048u;
    const UINT32 scanlines = 1536u;
    const UINT32 y_bytes = w * h_surf;

    ResetFake();
    FillSource(stride, scanlines, 0u);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = y_bytes + 4096u;
    m.pixel_format = kPixelFmtL008;
    m.plane_count = 0u;
    m.width = w;
    m.height = h_surf;
    m.planes[0].width = w;
    m.planes[0].height = h_surf;
    m.planes[0].bytes_per_row = w;
    m.planes[0].offset = 0u;
    m.planes[0].alloc_size = y_bytes + 4096u;

    for (UINT32 i = 0; i < y_bytes + 4096u + 64u; ++i) {
        g_dst[i] = 0xAAu;
    }
    g_clean_n = 0;

    const UINT32 src_need = stride * (h_surf - 1u) + w;   /* 只读 1080 行 */
    CheckI32("L008 1088->1080: rc",
             CopyIris2Nv12ToSurface(g_src, src_need, stride, scanlines, w, h_dec, &m,
                                    &FakeCacheClean, nullptr),
             kSurfaceOk);

    UINT32 bad = 0;
    for (UINT32 r = 0; r < h_surf; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[r * w + x] != Pat(x, r)) {
                ++bad;
            }
        }
    }
    CheckI32("L008 1088->1080: 1080 行 Y 逐字节", bad, 0);

    UINT32 intact = 0;
    for (UINT32 i = y_bytes; i < y_bytes + 4096u + 64u; ++i) {
        if (g_dst[i] == 0xAAu) {
            ++intact;
        }
    }
    CheckI32("L008 1088->1080: 没有写越过 Y 平面", intact, 4096u + 64u);
    CheckI32("L008 1088->1080: clean 1 次", g_clean_n, 1);
    Check("L008 1088->1080: clean 长度按 1080 行", g_clean[0].len == y_bytes);
}

/* 7e：'L008' 真越界必须仍然是 kSurfaceErrBounds（-9），不能因为换了分支就松掉。 */
void TestCopyL008Bounds()
{
    const UINT32 w = 256u;
    const UINT32 h = 128u;
    const UINT32 stride = 512u;
    const UINT32 scanlines = 512u;

    ResetFake();
    FillSource(stride, scanlines, 0u);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = w * h + 4096u;
    m.pixel_format = kPixelFmtL008;
    m.plane_count = 0u;
    m.width = w;
    m.height = h;
    m.planes[0].width = w;
    m.planes[0].height = h;
    m.planes[0].bytes_per_row = w;
    m.planes[0].offset = 0u;
    m.planes[0].alloc_size = w * h;

    const UINT32 src_size = stride * scanlines;
    const UINT32 src_need = stride * (h - 1u) + w;

    /* alloc 少一整行 -> RangeFits 失败 */
    MappedSurface small = m;
    small.planes[0].alloc_size = w * (h - 1u);
    CheckI32("L008 bounds: plane alloc 少一行",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &small, nullptr,
                                    nullptr),
             kSurfaceErrBounds);

    /* 映射长度差 1 字节（alloc 未知 -> 退回 size 边界） */
    MappedSurface trunc = m;
    trunc.size = w * h - 1u;
    trunc.planes[0].alloc_size = 0u;
    CheckI32("L008 bounds: 目标 size 截断 1 字节",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &trunc, nullptr,
                                    nullptr),
             kSurfaceErrBounds);

    /* 源截断 1 字节 / 刚好够用 */
    CheckI32("L008 bounds: 源截断 1 字节",
             CopyIris2Nv12ToSurface(g_src, src_need - 1u, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceErrBounds);
    CheckI32("L008 bounds: 源刚好够用",
             CopyIris2Nv12ToSurface(g_src, src_need, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceOk);

    /* 行装不下 copy_w -> geometry（不是 bounds） */
    MappedSurface narrow = m;
    narrow.plane_count = 1u;
    narrow.planes[0].bytes_per_row = w / 2u;
    CheckI32("L008 geometry: bpr < width",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &narrow, nullptr,
                                    nullptr),
             kSurfaceErrGeometry);

    /* 1D raw-byte 目标（bpr==0 且顶层 w/h==0）仍在分派前按几何拒绝 */
    MappedSurface raw;
    ZeroMappedSurface(&raw);
    raw.valid = true;
    raw.va = g_dst;
    raw.size = 0x310000u;
    raw.pixel_format = kPixelFmtL008;
    CheckI32("L008 raw1d: 无 2D 几何 -> geometry",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &raw, nullptr,
                                    nullptr),
             kSurfaceErrGeometry);
}

/* 7f：格式分派本身 —— '420v'/'420f' 仍要成功；'x420'/'xf20'/'BGRA' 必须是
 * kSurfaceErrUnsupportedFmt（-10），绝不能是 kSurfaceErrBounds（-9）。 */
void TestCopyFormatDispatch()
{
    const UINT32 w = 64u;
    const UINT32 h = 64u;
    const UINT32 stride = 512u;
    const UINT32 scanlines = 512u;
    const UINT32 uv_rows = h / 2u;
    const UINT32 bpr = 64u;

    ResetFake();
    FillSource(stride, scanlines, uv_rows);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = bpr * h + bpr * uv_rows;
    m.width = w;
    m.height = h;
    m.plane_count = 2u;
    m.planes[0].width = w;
    m.planes[0].height = h;
    m.planes[0].bytes_per_row = bpr;
    m.planes[0].offset = 0u;
    m.planes[0].alloc_size = bpr * h;
    m.planes[1].width = w;
    m.planes[1].height = uv_rows;
    m.planes[1].bytes_per_row = bpr;
    m.planes[1].offset = bpr * h;
    m.planes[1].alloc_size = bpr * uv_rows;

    const UINT32 src_size = stride * (scanlines + uv_rows);

    /* 8bit 双平面 NV12 的两个 range 变体：都必须拷成功 */
    m.pixel_format = kPixelFmt420v;
    CheckI32("dispatch: '420v' -> ok",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceOk);
    m.pixel_format = kPixelFmt420f;
    CheckI32("dispatch: '420f' -> ok",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceOk);

    /* 10bit 双平面（M3 槽位）：-10，不是 -9 */
    m.pixel_format = kPixelFmtX420;
    CheckI32("dispatch: 'x420' -> unsupported fmt",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceErrUnsupportedFmt);
    Check("dispatch: 'x420' 不是 bounds",
          CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m, nullptr, nullptr) !=
              kSurfaceErrBounds);
    m.pixel_format = kPixelFmtXf20;
    CheckI32("dispatch: 'xf20' -> unsupported fmt",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceErrUnsupportedFmt);

    /* 真未知格式：-10，不是 -9，也不是 -6 */
    m.pixel_format = 0x42475241u;   /* 'BGRA' */
    CheckI32("dispatch: 'BGRA' -> unsupported fmt",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceErrUnsupportedFmt);
    m.pixel_format = 0x78343232u;   /* 'x422' */
    CheckI32("dispatch: 'x422' -> unsupported fmt",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceErrUnsupportedFmt);

    /* plane_count 与格式不符：分派阶段就否掉 */
    m.pixel_format = kPixelFmt420v;
    m.plane_count = 1u;
    CheckI32("dispatch: '420v' pl=1 -> unsupported fmt",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceErrUnsupportedFmt);
    m.pixel_format = kPixelFmtX420;
    CheckI32("dispatch: 'x420' pl=1 -> unsupported fmt",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceErrUnsupportedFmt);
    m.pixel_format = kPixelFmtL008;
    m.plane_count = 2u;
    CheckI32("dispatch: 'L008' pl=2 -> unsupported fmt",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceErrUnsupportedFmt);

    /* 旧版合成几何（pixel_format==0）的 packed 回退必须仍然可用 */
    m.pixel_format = 0u;
    m.plane_count = 1u;
    m.planes[0].height = h;              /* packed 的 uv_offset = bpr * height */
    CheckI32("dispatch: pf=0 pl=1 packed -> ok",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceOk);
}

/* 8. v148 4K 硬解真机几何（copy=35.4~60.9ms 的那条路径）：
 *   源 3840x2160，IRIS2 的 512 对齐 stride=4096 / scanlines=2560（源实际占用
 *   4096 x (2560 + 1080) 字节）；目标 IOSurface 是 y_off=4096、y_bpr=3840、
 *   uv_off=8298496、uv_bpr=3840。断言三件事：
 *   a) Y(2160 行) / UV(1080 行) **每个字节**都等于源图案（逐字节 for 换成 memcpy
 *      后不许出现跨行错位或尾块丢字节）；
 *   b) y_off 之前的 4096 字节与映射尾后的 guard 一个字节都没被写；
 *   c) cache_clean 精确等于 (rows-1)*bpr + width —— 4K 下就是 Y 8,294,400 /
 *      UV 4,147,200 字节，边界由 KTrampolineCacheClean 按 64B 行向上对齐。 */
void TestCopy4KUhd()
{
    const UINT32 w = 3840u;
    const UINT32 h = 2160u;
    const UINT32 stride = 4096u;      /* ALIGN(3840,512) */
    const UINT32 scanlines = 2560u;   /* ALIGN(2160,512) + 余量 */
    const UINT32 uv_rows = h / 2u;
    const UINT32 y_off = 4096u;
    const UINT32 y_bpr = 3840u;
    const UINT32 uv_off = 8298496u;   /* y_off + y_bpr * h */
    const UINT32 uv_bpr = 3840u;
    const UINT32 size = uv_off + uv_bpr * uv_rows;
    const UINT32 guard = 4096u;
    const UINT32 src_need = stride * scanlines + (uv_rows - 1u) * stride + w;

    ResetFake();
    FillSourceInto(g_src, stride, scanlines + uv_rows);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = size;
    m.width = w;
    m.height = h;
    m.plane_count = 2u;
    m.planes[0].width = w;
    m.planes[0].height = h;
    m.planes[0].bytes_per_row = y_bpr;
    m.planes[0].offset = y_off;
    m.planes[0].alloc_size = y_bpr * h;
    m.planes[1].width = w;
    m.planes[1].height = uv_rows;
    m.planes[1].bytes_per_row = uv_bpr;
    m.planes[1].offset = uv_off;
    m.planes[1].alloc_size = uv_bpr * uv_rows;

    for (UINT32 i = 0; i < size + guard; ++i) {
        g_dst[i] = 0xAAu;
    }
    g_clean_n = 0;

    CheckI32("copy4k: rc",
             CopyIris2Nv12ToSurface(g_src, src_need, stride, scanlines, w, h, &m,
                                    &FakeCacheClean, nullptr),
             kSurfaceOk);

    /* Y 全量逐字节 */
    UINT32 bad = 0;
    for (UINT32 r = 0; r < h; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[y_off + static_cast<UINT64>(r) * y_bpr + x] != Pat(x, r)) {
                ++bad;
            }
        }
    }
    CheckI32("copy4k: 2160 行 Y 逐字节", bad, 0);

    /* UV 全量逐字节（源行号 = scanlines + r） */
    bad = 0;
    for (UINT32 r = 0; r < uv_rows; ++r) {
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[uv_off + static_cast<UINT64>(r) * uv_bpr + x] !=
                Pat(x, scanlines + r)) {
                ++bad;
            }
        }
    }
    CheckI32("copy4k: 1080 行 UV 逐字节", bad, 0);

    /* y_off 之前与映射尾部之外都不许写 */
    UINT32 intact = 0;
    for (UINT32 i = 0; i < y_off; ++i) {
        if (g_dst[i] == 0xAAu) {
            ++intact;
        }
    }
    CheckI32("copy4k: y_off 之前 4096 字节未被写", intact, y_off);

    intact = 0;
    for (UINT32 i = size; i < size + guard; ++i) {
        if (g_dst[i] == 0xAAu) {
            ++intact;
        }
    }
    CheckI32("copy4k: 映射尾后 guard 未被写", intact, guard);

    /* cache_clean 精确范围 */
    CheckI32("copy4k: clean 调用 2 次", g_clean_n, 2);
    Check("copy4k: clean Y 起点", g_clean[0].va == g_dst + y_off);
    Check("copy4k: clean Y 长度 == (h-1)*bpr + w",
          g_clean[0].len == (h - 1u) * y_bpr + w);
    CheckI32("copy4k: clean Y 长度值", static_cast<INT32>(g_clean[0].len),
             static_cast<INT32>((h - 1u) * y_bpr + w));
    Check("copy4k: clean UV 起点", g_clean[1].va == g_dst + uv_off);
    Check("copy4k: clean UV 长度 == (uv_rows-1)*bpr + w",
          g_clean[1].len == (uv_rows - 1u) * uv_bpr + w);

    /* 边界：源少 1 字节必须拒（精确需求按 (rows-1)*stride + w 算，不多读补齐行） */
    CheckI32("copy4k: 源少 1 字节 -> bounds",
             CopyIris2Nv12ToSurface(g_src, src_need - 1u, stride, scanlines, w, h, &m,
                                    nullptr, nullptr),
             kSurfaceErrBounds);
    CheckI32("copy4k: 源刚好够用 -> ok",
             CopyIris2Nv12ToSurface(g_src, src_need, stride, scanlines, w, h, &m, nullptr,
                                    nullptr),
             kSurfaceOk);
}

/* 9. 非 16 字节对齐的宽度（1918）+ 每行 2 字节 padding：memcpy 改造最容易在这里
 * 出错（编译器把尾块按 16B/32B 向量化往上补，就会写穿到下一行或行尾 padding）。
 * 断言行内 1918 字节全对、行尾 2 字节一个都没动、clean 精确等于
 * (rows-1)*bpr + width。 */
void TestCopyWidthNot16Aligned()
{
    const UINT32 w = 1918u;           /* 不是 16 的倍数 */
    const UINT32 h = 1080u;
    const UINT32 stride = 2048u;      /* 源仍是 512 对齐 */
    const UINT32 scanlines = 1088u;
    const UINT32 uv_rows = h / 2u;
    const UINT32 bpr = 1920u;         /* 行尾 2 字节 padding */
    const UINT32 uv_off = bpr * h;
    const UINT32 size = bpr * h + bpr * uv_rows;
    const UINT32 src_size = stride * (scanlines + uv_rows);

    ResetFake();
    FillSourceInto(g_src, stride, scanlines + uv_rows);

    MappedSurface m;
    ZeroMappedSurface(&m);
    m.valid = true;
    m.va = g_dst;
    m.size = size;
    m.width = w;
    m.height = h;
    m.plane_count = 2u;
    m.planes[0].width = w;
    m.planes[0].height = h;
    m.planes[0].bytes_per_row = bpr;
    m.planes[0].offset = 0u;
    m.planes[0].alloc_size = bpr * h;
    m.planes[1].width = w;
    m.planes[1].height = uv_rows;
    m.planes[1].bytes_per_row = bpr;
    m.planes[1].offset = uv_off;
    m.planes[1].alloc_size = bpr * uv_rows;

    for (UINT32 i = 0; i < size; ++i) {
        g_dst[i] = 0xAAu;
    }
    g_clean_n = 0;

    CheckI32("width1918: rc",
             CopyIris2Nv12ToSurface(g_src, src_size, stride, scanlines, w, h, &m,
                                    &FakeCacheClean, nullptr),
             kSurfaceOk);

    UINT32 bad = 0;
    UINT32 pad_intact = 0;
    for (UINT32 r = 0; r < h; ++r) {
        const UINT64 row = static_cast<UINT64>(r) * bpr;
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[row + x] != Pat(x, r)) {
                ++bad;
            }
        }
        for (UINT32 x = w; x < bpr; ++x) {
            if (g_dst[row + x] == 0xAAu) {
                ++pad_intact;
            }
        }
    }
    CheckI32("width1918: Y 逐字节", bad, 0);
    CheckI32("width1918: Y 行尾 padding 未被写", pad_intact, (bpr - w) * h);

    bad = 0;
    pad_intact = 0;
    for (UINT32 r = 0; r < uv_rows; ++r) {
        const UINT64 row = static_cast<UINT64>(uv_off) + static_cast<UINT64>(r) * bpr;
        for (UINT32 x = 0; x < w; ++x) {
            if (g_dst[row + x] != Pat(x, scanlines + r)) {
                ++bad;
            }
        }
        for (UINT32 x = w; x < bpr; ++x) {
            if (g_dst[row + x] == 0xAAu) {
                ++pad_intact;
            }
        }
    }
    CheckI32("width1918: UV 逐字节", bad, 0);
    CheckI32("width1918: UV 行尾 padding 未被写", pad_intact, (bpr - w) * uv_rows);

    CheckI32("width1918: clean 调用 2 次", g_clean_n, 2);
    Check("width1918: clean Y 长度 == (h-1)*bpr + w",
          g_clean[0].len == (h - 1u) * bpr + w);
    Check("width1918: clean UV 长度 == (uv_rows-1)*bpr + w",
          g_clean[1].len == (uv_rows - 1u) * bpr + w);
}

/* ================================================================== *
 * v152：SMMU 黑洞页零拷贝 —— 几何规划器 / PA 页表拼装器 / 桥接钩子
 * ================================================================== *
 * 4 组几何全部来自真机实测（iPadOS 21H461 dagu 的 IOSurface 形状）：
 *   plane0.offset 恒为 4096（surface 头部占一页），plane1.offset 是 Y 段之后第一个
 *   1 KB 对齐被 IOSurface 放 UV 的页，size 是 mem_map 的长度。
 * 期望值不是"抄回来的一组数"，而是按 NV12_128 的公式 + 页拼装规则**独立算出来**的，
 * 所以这些断言能卡住规划器里任何一处公式错位。 */

struct PlanCase {
    const char *name;
    UINT32 w, h, p0, p1, size;          /* 输入：coded 尺寸 + 真机 IOSurface 几何 */
    UINT32 y_scan, uv_scan;             /* 期望：NV12_128 的 scanlines */
    UINT32 y_start, y_real, y_dummy;    /* 期望：Y 段页拼装 */
    UINT32 uv_start, uv_real, uv_dummy; /* 期望：UV 段页拼装 */
    UINT32 total, iris_total;           /* 期望：PA 表长度 / IOVA 字节数 */
};

const PlanCase kPlanCases[4] = {
    /* 4K HEVC（9 号真机）：Y 段刚好等于 NV12_128 的 Y 段，Y 洞 0 页 */
    { "4k-hevc", 3840u, 2176u, 4096u, 8359936u, 12546048u, 2176u, 1088u,
      1u, 2040u, 0u, 2041u, 1020u, 0u, 3060u, 12533760u },
    /* 4K H.264（8 号真机）：Y 段少 15 页（60 KB），UV 段只剩 1013 页真页 + 7 页洞 */
    { "4k-h264", 3840u, 2160u, 4096u, 8298496u, 12445696u, 2176u, 1088u,
      1u, 2025u, 15u, 2026u, 1013u, 7u, 3060u, 12533760u },
    /* 1080p（2 号真机）：两段都严丝合缝 */
    { "1080p", 1920u, 1080u, 4096u, 2093056u, 3141632u, 1088u, 544u,
      1u, 510u, 0u, 511u, 255u, 0u, 765u, 3133440u },
    /* 720p（1 号真机）：720 补齐到 736 行 → Y 洞 5 页；UV 544→368 行 115 页里 113 真 */
    { "720p", 1280u, 720u, 4096u, 925696u, 1386496u, 736u, 368u,
      1u, 225u, 5u, 226u, 113u, 2u, 345u, 1413120u },
};

/* 造一个"形状与真机一致"的 MappedSurface：bpr 取 NV12_128 的 stride（白名单要求）。 */
void MakePlanSurface(MappedSurface *m, UINT32 w, UINT32 h, UINT32 p0, UINT32 p1, UINT32 size,
                     UINT32 fmt, UINT32 plane_count)
{
    ZeroMappedSurface(m);
    const UINT32 stride = ((w + 127u) / 128u) * 128u;
    m->valid = true;
    m->va = g_dst;
    m->size = size;
    m->width = w;
    m->height = h;
    m->pixel_format = fmt;
    m->plane_count = plane_count;
    m->planes[0].width = w;
    m->planes[0].height = h;
    m->planes[0].bytes_per_row = stride;
    m->planes[0].offset = p0;
    m->planes[0].alloc_size = (p1 > p0) ? (p1 - p0) : 0u;
    m->planes[1].width = w;
    m->planes[1].height = (h + 1u) / 2u;
    m->planes[1].bytes_per_row = stride;
    m->planes[1].offset = p1;
    m->planes[1].alloc_size = (size > p1) ? (size - p1) : 0u;
}

void TestZeroCopyPlanRealGeometries()
{
    char label[96];
    for (UINT32 i = 0; i < 4u; ++i) {
        const PlanCase &c = kPlanCases[i];
        MappedSurface m;
        MakePlanSurface(&m, c.w, c.h, c.p0, c.p1, c.size, kPixelFmt420v, 2u);

        ZeroCopyPlan plan;
        /* 预先填垃圾：成功路径必须逐字段覆盖，"只翻 eligible"不算实现 */
        plan.eligible = false;
        plan.iris_stride = 0xAAAAu;
        plan.iris_total_bytes = 0xAAAAu;
        plan.total_pages = 0xAAAAu;

        const BOOL ok = PlanZeroCopyNv12_128(m, c.w, c.h, &plan);
        std::snprintf(label, sizeof(label), "plan[%s]: 规划成功", c.name);
        Check(label, ok == true && plan.eligible == true);
        std::snprintf(label, sizeof(label), "plan[%s]: stride == coded_w", c.name);
        CheckI32(label, static_cast<INT32>(plan.iris_stride), static_cast<INT32>(c.w));
        std::snprintf(label, sizeof(label), "plan[%s]: y_scanlines", c.name);
        CheckI32(label, static_cast<INT32>(plan.iris_y_scanlines), static_cast<INT32>(c.y_scan));
        std::snprintf(label, sizeof(label), "plan[%s]: uv_scanlines", c.name);
        CheckI32(label, static_cast<INT32>(plan.iris_uv_scanlines), static_cast<INT32>(c.uv_scan));
        std::snprintf(label, sizeof(label), "plan[%s]: y_start_page", c.name);
        CheckI32(label, static_cast<INT32>(plan.y_start_page), static_cast<INT32>(c.y_start));
        std::snprintf(label, sizeof(label), "plan[%s]: y_real_pages", c.name);
        CheckI32(label, static_cast<INT32>(plan.y_real_pages), static_cast<INT32>(c.y_real));
        std::snprintf(label, sizeof(label), "plan[%s]: y_dummy_pages", c.name);
        CheckI32(label, static_cast<INT32>(plan.y_dummy_pages), static_cast<INT32>(c.y_dummy));
        std::snprintf(label, sizeof(label), "plan[%s]: uv_start_page", c.name);
        CheckI32(label, static_cast<INT32>(plan.uv_start_page), static_cast<INT32>(c.uv_start));
        std::snprintf(label, sizeof(label), "plan[%s]: uv_real_pages", c.name);
        CheckI32(label, static_cast<INT32>(plan.uv_real_pages), static_cast<INT32>(c.uv_real));
        std::snprintf(label, sizeof(label), "plan[%s]: uv_dummy_pages", c.name);
        CheckI32(label, static_cast<INT32>(plan.uv_dummy_pages), static_cast<INT32>(c.uv_dummy));
        std::snprintf(label, sizeof(label), "plan[%s]: total_pages", c.name);
        CheckI32(label, static_cast<INT32>(plan.total_pages), static_cast<INT32>(c.total));
        std::snprintf(label, sizeof(label), "plan[%s]: iris_total_bytes", c.name);
        CheckI32(label, static_cast<INT32>(plan.iris_total_bytes),
                 static_cast<INT32>(c.iris_total));

        /* 跨字段自洽：Y 段 = y_scan*stride，UV 段 = AlignUp(stride*uv_scan, 4096) ——
         * 这两条把"页数"和"scanlines"两边钉在一起，任何一边错都过不去。 */
        std::snprintf(label, sizeof(label), "plan[%s]: Y 页数覆盖 Y 段字节", c.name);
        Check(label, static_cast<UINT64>(plan.y_real_pages + plan.y_dummy_pages) * 4096u ==
                         static_cast<UINT64>(plan.iris_y_scanlines) * plan.iris_stride);
        const UINT64 uv_bytes = static_cast<UINT64>(plan.iris_stride) * plan.iris_uv_scanlines;
        std::snprintf(label, sizeof(label), "plan[%s]: UV 页数覆盖 UV 段字节", c.name);
        Check(label, static_cast<UINT64>(plan.uv_real_pages + plan.uv_dummy_pages) * 4096u ==
                         ((uv_bytes + 4095u) / 4096u) * 4096u);
        /* 整张 PA 表至少覆盖 IRIS2 要写的全部 IOVA 字节 */
        std::snprintf(label, sizeof(label), "plan[%s]: PA 表覆盖 iris_total", c.name);
        Check(label, static_cast<UINT64>(plan.total_pages) * 4096u >=
                         static_cast<UINT64>(plan.iris_total_bytes));
    }
}

/* 拒绝矩阵：每一个都必须是"eligible = false 且输出整体清零"。 */
void CheckPlanRejected(const char *name, const MappedSurface &m, UINT32 w, UINT32 h)
{
    ZeroCopyPlan plan;
    plan.eligible = true;      /* 预先置真：拒绝路径必须把它清掉 */
    plan.total_pages = 12345u;
    plan.y_real_pages = 12345u;

    const BOOL ok = PlanZeroCopyNv12_128(m, w, h, &plan);
    char label[112];
    std::snprintf(label, sizeof(label), "plan-reject[%s]: 返回 false", name);
    Check(label, ok == false);
    std::snprintf(label, sizeof(label), "plan-reject[%s]: eligible 已清零", name);
    Check(label, plan.eligible == false);
    std::snprintf(label, sizeof(label), "plan-reject[%s]: total_pages 已清零", name);
    Check(label, plan.total_pages == 0u);
    std::snprintf(label, sizeof(label), "plan-reject[%s]: y_real_pages 已清零", name);
    Check(label, plan.y_real_pages == 0u);
}

void TestZeroCopyPlanRejects()
{
    /* 0) nullptr 输出：直接 false，不崩 */
    MappedSurface m;
    MakePlanSurface(&m, 1920u, 1080u, 4096u, 2093056u, 3141632u, kPixelFmt420v, 2u);
    Check("plan-reject[null-out]: false", PlanZeroCopyNv12_128(m, 1920u, 1080u, nullptr) == false);

    /* 1) 未 valid / plane_count < 2 */
    MappedSurface bad = m;
    bad.valid = false;
    CheckPlanRejected("not-valid", bad, 1920u, 1080u);
    bad = m;
    bad.plane_count = 1u;
    CheckPlanRejected("single-plane", bad, 1920u, 1080u);

    /* 2) 格式白名单：'L008' / 'x420' / 0 一律拒（即使几何本身完全合法） */
    bad = m;
    bad.pixel_format = kPixelFmtL008;
    CheckPlanRejected("fmt-L008", bad, 1920u, 1080u);
    bad = m;
    bad.pixel_format = kPixelFmtX420;
    CheckPlanRejected("fmt-x420", bad, 1920u, 1080u);
    bad = m;
    bad.pixel_format = kPixelFmtXf20;
    CheckPlanRejected("fmt-xf20", bad, 1920u, 1080u);
    bad = m;
    bad.pixel_format = 0u;
    CheckPlanRejected("fmt-zero", bad, 1920u, 1080u);

    /* 3) 竖屏 1080x1920：bpr=1088 对 NV12_128 的 stride=1152（差 64 字节）→ 自动回退 */
    MappedSurface portrait;
    MakePlanSurface(&portrait, 1080u, 1920u, 4096u, 2093056u, 3141632u, kPixelFmt420v, 2u);
    portrait.planes[0].bytes_per_row = 1088u;
    portrait.planes[1].bytes_per_row = 1088u;
    CheckPlanRejected("portrait-1080x1920-bpr1088", portrait, 1080u, 1920u);

    /* 4) 页对齐红线：p0 / p1 任一非 4096 对齐即拒 */
    bad = m;
    bad.planes[0].offset = 4090u;
    CheckPlanRejected("p0-unaligned", bad, 1920u, 1080u);
    bad = m;
    bad.planes[1].offset = 2093057u;
    bad.size = 3141633u;
    CheckPlanRejected("p1-unaligned", bad, 1920u, 1080u);
    bad = m;
    bad.planes[1].offset = 2048u;      /* UV 跑到 Y 前面 */
    CheckPlanRejected("p1-before-p0", bad, 1920u, 1080u);

    /* 5) Y 段：y_span 超过 NV12_128 的 Y 段（512 页 > 510 页） */
    MappedSurface span;
    MakePlanSurface(&span, 1920u, 1080u, 4096u, 2097152u, 3145728u, kPixelFmt420v, 2u);
    CheckPlanRejected("y-span-gt-iris-y-bytes", span, 1920u, 1080u);
    /*    以及 y_span 装不下可见 Y 行：coded_h*stride = 1080*1920 = 2073600 字节，
     *    这里 y_span 只有 504 页 = 2064384 字节（少 27 行），必须回退 memcpy。 */
    MappedSurface shorty;
    MakePlanSurface(&shorty, 1920u, 1080u, 4096u, 2068480u, 3141632u, kPixelFmt420v, 2u);
    CheckPlanRejected("y-span-lt-visible-rows", shorty, 1920u, 1080u);

    /* 6) dst.size 装不下可见 UV 行：少 1 字节就要回退 memcpy */
    MappedSurface tiny;
    MakePlanSurface(&tiny, 1920u, 1080u, 4096u, 2093056u, 2093056u + 1036800u - 1u,
                    kPixelFmt420v, 2u);
    CheckPlanRejected("size-lt-visible-uv", tiny, 1920u, 1080u);
    /*    刚好够（不差那 1 字节）必须过，证明上面的拒绝不是别的原因 */
    MappedSurface exact;
    MakePlanSurface(&exact, 1920u, 1080u, 4096u, 2093056u, 2093056u + 1036800u,
                    kPixelFmt420v, 2u);
    ZeroCopyPlan plan;
    Check("plan-reject[exact-uv]: 恰好装下 → 放行",
          PlanZeroCopyNv12_128(exact, 1920u, 1080u, &plan) == true && plan.eligible == true);

    /* 7) coded 下限：< 96 的尺寸没有硬解路径 */
    MappedSurface small;
    MakePlanSurface(&small, 64u, 1080u, 4096u, 2093056u, 3141632u, kPixelFmt420v, 2u);
    CheckPlanRejected("coded-w-64", small, 64u, 1080u);
    /*    h == 96 本身是合法下限，但把 1080p 的 p1 套到 96 行上（y_span 远大于 Y 段）
     *    必须由"y_span > iris_y_bytes"这条拒掉，不能靠尺寸下限侥幸通过。 */
    MakePlanSurface(&small, 1920u, 96u, 4096u, 2093056u, 3141632u, kPixelFmt420v, 2u);
    CheckPlanRejected("coded-h-96-with-1080p-y-span", small, 1920u, 96u);

    /* 注：「(iris_y_bytes - y_span) 非 4096 整数倍」这条防御性检查在**数学上不可达**：
     * stride 是 128 的倍数、y_scan 是 32 的倍数 ⇒ stride*y_scan 恒为 4096 的倍数，
     * 而两个 offset 也已 4096 对齐 ⇒ y_span 也是 4096 的倍数。这条断言就是证据。 */
    for (UINT32 i = 0; i < 4u; ++i) {
        const PlanCase &c = kPlanCases[i];
        const UINT64 y_bytes = static_cast<UINT64>(c.w) * c.y_scan;
        Check("plan-reject[y-scan-page-multiple]: Y 段字节恒为 4096 倍数",
              (y_bytes % 4096u) == 0u);
    }
}

/* PA 页表拼装：4K H.264 那一组（3060 页里 3060-22 真页 + 22 哑页） */
UINT64 g_surf_pas[3039];
UINT64 g_pa_out[3072];

void TestZeroCopyPaTable()
{
    enum : UINT32 { kSurfPages = 3039u, kOutCap = 3072u };
    const UINT64 kDummy = 0xDEAD0000ULL;   /* 4 KB 对齐、非 0、与下面 surf 区间不重叠 */
    const UINT64 kSentinel = 0xFFFFFFFFFFFFFFFFULL;

    MappedSurface m;
    MakePlanSurface(&m, 3840u, 2160u, 4096u, 8298496u, 12445696u, kPixelFmt420v, 2u);
    ZeroCopyPlan plan;
    Check("patable: 4k-h264 规划成功",
          PlanZeroCopyNv12_128(m, 3840u, 2160u, &plan) == true && plan.eligible == true);
    CheckI32("patable: plan.total_pages", static_cast<INT32>(plan.total_pages), 3060);

    /* 3039 个互不相同的测试 PA（页对齐、非 0） */
    for (UINT32 i = 0; i < kSurfPages; ++i) {
        g_surf_pas[i] = 0x10000000ULL + static_cast<UINT64>(i + 1u) * 4096u;
    }
    for (UINT32 i = 0; i < kOutCap; ++i) {
        g_pa_out[i] = kSentinel;
    }

    UINT32 count = 0u;
    const INT32 rc =
        BuildZeroCopyPaTable(plan, g_surf_pas, kSurfPages, kDummy, g_pa_out, kOutCap, &count);
    CheckI32("patable: rc", rc, kSurfaceOk);
    CheckI32("patable: out_count == total_pages", static_cast<INT32>(count), 3060);

    /* [0..2024] == surf_pas[1..2025]（2025 页 Y 真页，y_start_page == 1） */
    UINT32 bad = 0;
    for (UINT32 i = 0; i < 2025u; ++i) {
        if (g_pa_out[i] != g_surf_pas[1u + i]) {
            ++bad;
        }
    }
    CheckI32("patable: Y 真页 [0..2024] == surf[1..2025]", static_cast<INT32>(bad), 0);

    /* [2025..2039] == dummy（Y 洞 15 页） */
    bad = 0;
    for (UINT32 i = 2025u; i < 2040u; ++i) {
        if (g_pa_out[i] != kDummy) {
            ++bad;
        }
    }
    CheckI32("patable: Y 洞 [2025..2039] == dummy（15 页）", static_cast<INT32>(bad), 0);

    /* [2040..3052] == surf_pas[2026..3038]（1013 页 UV 真页） */
    bad = 0;
    for (UINT32 i = 0; i < 1013u; ++i) {
        if (g_pa_out[2040u + i] != g_surf_pas[2026u + i]) {
            ++bad;
        }
    }
    CheckI32("patable: UV 真页 [2040..3052] == surf[2026..3038]", static_cast<INT32>(bad), 0);

    /* [3053..3059] == dummy（UV 洞 7 页） */
    bad = 0;
    for (UINT32 i = 3053u; i < 3060u; ++i) {
        if (g_pa_out[i] != kDummy) {
            ++bad;
        }
    }
    CheckI32("patable: UV 洞 [3053..3059] == dummy（7 页）", static_cast<INT32>(bad), 0);

    /* 哑页复用 22 次；容量之外一个字节都没写 */
    UINT32 dummy_n = 0u;
    for (UINT32 i = 0; i < 3060u; ++i) {
        if (g_pa_out[i] == kDummy) {
            ++dummy_n;
        }
    }
    CheckI32("patable: dummy 复用 22 页", static_cast<INT32>(dummy_n), 22);
    Check("patable: out[3060] 未被写", g_pa_out[3060] == kSentinel);

    /* ---- 错误矩阵 ---- */
    count = 777u;
    CheckI32("patable: dummy 非对齐 -> err",
             BuildZeroCopyPaTable(plan, g_surf_pas, kSurfPages, 0xDEAD0001ULL, g_pa_out, kOutCap,
                                  &count),
             kSurfaceErrInvalidArg);
    CheckI32("patable: dummy == 0 -> err",
             BuildZeroCopyPaTable(plan, g_surf_pas, kSurfPages, 0u, g_pa_out, kOutCap, &count),
             kSurfaceErrInvalidArg);
    CheckI32("patable: surf_page_count 越界 -> bounds",
             BuildZeroCopyPaTable(plan, g_surf_pas, kSurfPages - 1u, kDummy, g_pa_out, kOutCap,
                                  &count),
             kSurfaceErrBounds);
    CheckI32("patable: out_cap 少 1 页 -> err",
             BuildZeroCopyPaTable(plan, g_surf_pas, kSurfPages, kDummy, g_pa_out, 3059u, &count),
             kSurfaceErrInvalidArg);
    CheckI32("patable: out_pas 为空 -> err",
             BuildZeroCopyPaTable(plan, g_surf_pas, kSurfPages, kDummy, nullptr, kOutCap, &count),
             kSurfaceErrInvalidArg);
    CheckI32("patable: surf_pas 为空 -> err",
             BuildZeroCopyPaTable(plan, nullptr, kSurfPages, kDummy, g_pa_out, kOutCap, &count),
             kSurfaceErrInvalidArg);
    ZeroCopyPlan none;
    memset(&none, 0, sizeof(none));
    none.total_pages = plan.total_pages;
    CheckI32("patable: eligible == false -> err",
             BuildZeroCopyPaTable(none, g_surf_pas, kSurfPages, kDummy, g_pa_out, kOutCap,
                                  &count),
             kSurfaceErrInvalidArg);

    /* 被引用的真页为 0 / 非页对齐：整表拒，且 out_pas 一个字节都不写 */
    const UINT64 saved5 = g_surf_pas[5];
    for (UINT32 i = 0; i < kOutCap; ++i) {
        g_pa_out[i] = kSentinel;
    }
    g_surf_pas[5] = 0u;
    count = 999u;
    CheckI32("patable: 真页为 0 -> err",
             BuildZeroCopyPaTable(plan, g_surf_pas, kSurfPages, kDummy, g_pa_out, kOutCap, &count),
             kSurfaceErrInvalidArg);
    Check("patable: 失败时 out_count 归 0", count == 0u);
    Check("patable: 失败时 out_pas 未写", g_pa_out[0] == kSentinel && g_pa_out[3059] == kSentinel);
    g_surf_pas[5] = saved5;

    const UINT64 saved2030 = g_surf_pas[2030];
    g_surf_pas[2030] = 0x10000800ULL;   /* 页内偏移 0x800 */
    CheckI32("patable: 真页非对齐 -> err",
             BuildZeroCopyPaTable(plan, g_surf_pas, kSurfPages, kDummy, g_pa_out, kOutCap, &count),
             kSurfaceErrInvalidArg);
    g_surf_pas[2030] = saved2030;

    /* 恢复后必须重新成功（证明上面的失败没有污染输入） */
    CheckI32("patable: 复原后再次成功",
             BuildZeroCopyPaTable(plan, g_surf_pas, kSurfPages, kDummy, g_pa_out, kOutCap, &count),
             kSurfaceOk);
    CheckI32("patable: 复原后页数", static_cast<INT32>(count), 3060);
}

/* 桥接层的两个新钩子：ExtractPhysPages / InvalidateCleanRange */
void TestZeroCopyBridgeHooks()
{
    ResetFake();
    g_f.va = g_dst;
    g_f.size = 128u * 128u * 3u / 2u;
    g_f.off1 = 128u * 128u;
    g_f.alloc0 = 128u * 128u;
    g_f.alloc1 = 128u * 64u;

    SurfaceOps ops = MakeOps();
    SurfaceBridge bridge;
    CheckI32("zchooks: init", bridge.Init(&ops), kSurfaceOk);

    MappedSurface m;
    ZeroMappedSurface(&m);
    CheckI32("zchooks: map ok", bridge.MapById(0x2A2Au, nullptr, &m), kSurfaceOk);

    UINT64 pas[4] = { 0u, 0u, 0u, 0u };
    UINT32 n = 0u;
    g_phys_calls = 0;
    CheckI32("zchooks: ExtractPhysPages ok", bridge.ExtractPhysPages(&m, pas, 4u, &n), kSurfaceOk);
    CheckI32("zchooks: get_phys_pages 被调用 1 次", g_phys_calls, 1);
    CheckI32("zchooks: cap 透传", static_cast<INT32>(g_phys_cap), 4);
    CheckI32("zchooks: 回填页数", static_cast<INT32>(n), 2);
    Check("zchooks: PA 透传", pas[0] == 0x20000000ULL && pas[1] == 0x20001000ULL);

    /* 参数/状态非法一律拒绝，且不调回调 */
    g_phys_calls = 0;
    CheckI32("zchooks: 未 valid -> err", bridge.ExtractPhysPages(nullptr, pas, 4u, &n),
             kSurfaceErrInvalidArg);
    MappedSurface dead = m;
    dead.valid = false;
    CheckI32("zchooks: dead surface -> err", bridge.ExtractPhysPages(&dead, pas, 4u, &n),
             kSurfaceErrInvalidArg);
    CheckI32("zchooks: out_pas 空 -> err", bridge.ExtractPhysPages(&m, nullptr, 4u, &n),
             kSurfaceErrInvalidArg);
    CheckI32("zchooks: out_count 空 -> err", bridge.ExtractPhysPages(&m, pas, 4u, nullptr),
             kSurfaceErrInvalidArg);
    CheckI32("zchooks: 非法路径没调回调", g_phys_calls, 0);

    /* ops 表没装 get_phys_pages ⇒ 负值（调用方回退 memcpy），不崩 */
    SurfaceOps nohooks = MakeOps();
    nohooks.get_phys_pages = nullptr;
    nohooks.cache_inv_clean = nullptr;
    SurfaceBridge bare;
    CheckI32("zchooks: bare init", bare.Init(&nohooks), kSurfaceOk);
    UINT32 bn = 5u;
    CheckI32("zchooks: 无回调 -> err", bare.ExtractPhysPages(&m, pas, 4u, &bn),
             kSurfaceErrInvalidArg);
    CheckI32("zchooks: 无回调时 out_count 归 0", static_cast<INT32>(bn), 0);
    /* 无 cache_inv_clean 是安全 no-op（不是错误路径） */
    bare.InvalidateCleanRange(g_dst, 4096u);
    Check("zchooks: 无 cache_inv_clean 时 no-op 不崩", true);

    /* 有回调：精确记录 (va, len) */
    g_inv_calls = 0;
    g_inv_va = 0u;
    g_inv_len = 0u;
    bridge.InvalidateCleanRange(g_dst + 4096, 8192u);
    CheckI32("zchooks: cache_inv_clean 调用 1 次", g_inv_calls, 1);
    Check("zchooks: va 透传", g_inv_va == reinterpret_cast<UINT64>(g_dst + 4096));
    CheckI32("zchooks: len 透传", static_cast<INT32>(g_inv_len), 8192);
    bridge.InvalidateCleanRange(nullptr, 8192u);
    bridge.InvalidateCleanRange(g_dst, 0u);
    CheckI32("zchooks: 空 va / 零 len 不回调", g_inv_calls, 1);

    bridge.Unmap(&m);
    Check("zchooks: 零泄漏", NoLeaks());
    /* Unmap 后缓存字段归零（smmu_* 也一起） */
    Check("zchooks: Unmap 清 smmu 缓存",
          m.smmu_tried == false && m.smmu_iova == 0u && m.smmu_pages == 0u);
}

/* v153: SurfaceBridge::PagesAreUncached fail-closed semantics. */
BOOL g_mock_uncached_ret = false;
UINT32 g_mock_uncached_attr = 0u;
INT32 g_mock_uncached_calls = 0;

BOOL MockPagesUncached(VOID *ctx, const UINT64 *pas, UINT32 count, UINT32 *out_sample_attr)
{
    (VOID)ctx;
    (VOID)pas;
    (VOID)count;
    ++g_mock_uncached_calls;
    if (out_sample_attr != nullptr) {
        *out_sample_attr = g_mock_uncached_attr;
    }
    return g_mock_uncached_ret;
}

void TestPagesAreUncachedFailClosed()
{
    UINT64 pas[2] = { 0x80000000ULL, 0x80001000ULL };
    UINT32 attr = 0xDEADBEEFu;

    /* 1) Uninitialized bridge -> fail-closed false, clears sample_attr */
    SurfaceBridge uninit;
    Check("uncached: uninit -> false", !uninit.PagesAreUncached(pas, 2u, &attr));
    Check("uncached: uninit clears attr", attr == 0u);

    /* 2) Missing callback -> fail-closed false */
    SurfaceOps no_cb = MakeOps();
    no_cb.pages_uncached = nullptr;
    SurfaceBridge b_nocb;
    CheckI32("uncached: nocb init", b_nocb.Init(&no_cb), kSurfaceOk);
    attr = 0x1234u;
    Check("uncached: nullptr cb -> false", !b_nocb.PagesAreUncached(pas, 2u, &attr));
    Check("uncached: nullptr cb clears attr", attr == 0u);

    /* 3) Installed callback: invalid args fail-closed without calling hook */
    SurfaceOps with_cb = MakeOps();
    with_cb.pages_uncached = &MockPagesUncached;
    SurfaceBridge b;
    CheckI32("uncached: with_cb init", b.Init(&with_cb), kSurfaceOk);
    g_mock_uncached_calls = 0;
    Check("uncached: null pas -> false", !b.PagesAreUncached(nullptr, 2u, &attr));
    Check("uncached: zero count -> false", !b.PagesAreUncached(pas, 0u, &attr));
    CheckI32("uncached: invalid args skipped cb", g_mock_uncached_calls, 0);

    /* 4) All pages NC (e.g. VM_WIMG_RT 0x17) -> true + attr forwarded */
    g_mock_uncached_ret = true;
    g_mock_uncached_attr = 0x17u;
    Check("uncached: all NC -> true", b.PagesAreUncached(pas, 2u, &attr));
    Check("uncached: attr 0x17 forwarded", attr == 0x17u);
    CheckI32("uncached: cb called once", g_mock_uncached_calls, 1);

    /* 5) Cacheable page encountered (0x12) -> false + offending attr forwarded */
    g_mock_uncached_ret = false;
    g_mock_uncached_attr = 0x12u;
    Check("uncached: cacheable -> false", !b.PagesAreUncached(pas, 2u, &attr));
    Check("uncached: offending attr 0x12 forwarded", attr == 0x12u);
}

}  /* namespace */

int main()
{
    TestPrologue();
    TestInitRejects();
    TestMapByIdSuccess();
    TestMapByIdRaw1DRing();
    TestMapByIdFailures();
    TestMarkDirty();
    TestCopy128Tight();
    TestCopy128Padded();
    TestCopy1920x1080();
    TestCopyPackedSinglePlane();
    TestCopyPlaneAllocBeyondSize();
    TestCopy1088MacroblockIntoSlightlySmaller();
    TestCopyRejects();
    TestClassifySurfaceFormat();
    TestCopyL008LiveGeometry();
    TestCopyL008PlaneWHZeroFallback();
    TestCopyL008Crop1088To1080();
    TestCopyL008Bounds();
    TestCopyFormatDispatch();
    TestCopy4KUhd();
    TestCopyWidthNot16Aligned();
    TestZeroCopyPlanRealGeometries();
    TestZeroCopyPlanRejects();
    TestZeroCopyPaTable();
    TestZeroCopyBridgeHooks();
    TestPagesAreUncachedFailClosed();

    if (g_fails != 0) {
        std::printf("test_video_surface: %d/%d checks FAILED\n", g_fails, g_checks);
        return 1;
    }
    std::printf("test_video_surface: ok (%d checks)\n", g_checks);
    return 0;
}

/* test_apple_d5500.cpp —— AppleD5500Core（M2 Wave 2）host 侧全量回归
 *
 * 覆盖：
 *   A. ABI 自洽 + computeRingSize 公式（H.264 3WH；HEVC 4WH / 2WH&~3 / 1 MiB 下限）；
 *   B. 状态机 0→1→2→3 的每一条越态边 + 每条 ABI 错误码
 *      （0x134 / 0x136 / 0x138 / 0xE00002BC / 0xE00002C2 / 0xE00002CD）；
 *   C. 端到端：avcC → 参数集缓存，AVCC→Annex-B，512B-stride IRIS2 NV12 →
 *      tight IOSurface 逐字节比对，0x410 记录镜像（ringBase+ringSize+0x410*(n&0xF)），
 *      MarkDirty / cache_clean 次数，异步回调 {frame, 0, slot}；
 *   D. ring 折返（ringOffset 接近尾部、slice 跨过 ringSize 回到 0）安全拼接；
 *   E. ring 尺寸公式 vs surface 尺寸的回退路径（surfaceSize - 0x10000）与不足时报错；
 *   F. HEVC hvcC 参数集 + 真实 ring 公式 + DPB 提示；
 *   G. 失败路径：DRM / enableIOFenceMode / 坏槽 / 未映射槽 / 0 字节 / ringOffset 越界 /
 *      环容量不一致 / 码流转换失败 / backend 失败 / NV12 拷贝失败（都必须 release_frame）；
 *   H. Teardown 任意状态可调、可重复、零泄漏（surface/lock/map/scratch/session 全回零）。
 *   I. v143 逐阶段微秒 trace：确定性步进时钟下的 frames / sum / max / last 与
 *      on_frame_perf 回调，以及未注入时钟时 perf_ 恒 0 的零开销路径。
 *
 * 由 tests/run-host-tests.sh 自动纳入：只要求 test_*.cpp + 自带 main。
 */
#define DAGU_VIDEO_HOST_TEST 1

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>

#include "../services/DaguVideoSurface.cpp"
#include "../services/AppleD5500Core.cpp"

using namespace dagu_video;
namespace abi = d5500;

/* ------------------------------------------------------------------ *
 * 断言
 * ------------------------------------------------------------------ */
namespace {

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
        std::printf("FAIL %s: got %d want %d\n", label, static_cast<int>(got), static_cast<int>(want));
    }
}

void CheckU32(const char *label, UINT32 got, UINT32 want)
{
    ++g_checks;
    if (got != want) {
        ++g_fails;
        std::printf("FAIL %s: got 0x%x want 0x%x\n", label, got, want);
    }
}

void CheckIor(const char *label, INT32 got, UINT32 want_u32)
{
    ++g_checks;
    if (ReturnCodeU32(got) != want_u32) {
        ++g_fails;
        std::printf("FAIL %s: got 0x%08x want 0x%08x\n", label, ReturnCodeU32(got), want_u32);
    }
}

void CheckU64(const char *label, UINT64 got, UINT64 want)
{
    ++g_checks;
    if (got != want) {
        ++g_fails;
        std::printf("FAIL %s: got %llu want %llu\n", label,
                    static_cast<unsigned long long>(got),
                    static_cast<unsigned long long>(want));
    }
}

template <typename T>
void Zero(T &v)
{
    std::memset(&v, 0, sizeof(v));
}

/* ------------------------------------------------------------------ *
 * 假 IOSurface 层
 * ------------------------------------------------------------------ */
struct FakeSurf {
    UINT32            id;
    UINT8            *va;
    UINT32            size;
    UINT32            width;
    UINT32            height;
    UINT32            pixel_format;
    UINT32            plane_count;
    SurfacePlaneInfo  planes[2];
    int               live;
};

enum { kMaxFakeSurf = 4u };

/* v152：跨 fake 层的**事件序列**。零拷贝的释放铁律是"顺序"而不是"都发生过"：SMMU 窗口
 * （unmap iova）必须严格早于 IOSurface 的 unmap/release。计数器证明不了这一点，序列能。 */
enum : int {
    kEvUnmapIova = 1,
    kEvUnmapMemDesc = 2,
    kEvReleaseSurface = 3,
    kEvCacheInvClean = 4
};

struct FakeSurfaceState {
    FakeSurf surf[kMaxFakeSurf];
    int      surf_count;
    int      live_surface;
    int      live_map;
    int      lock_depth;
    int      lookups;
    int      releases;
    int      lock_calls;
    int      unlock_calls;
    int      map_calls;
    int      unmap_calls;
    int      geom_calls;
    int      fail_lock;
    int      fail_map;
    int      fail_geom;
    /* v152: ordered event log + the two zero-copy surface callbacks' call counts. */
    int      event_count;
    int      events[32];
    int      phys_pages_calls;
    int      inv_clean_calls;
};

FakeSurfaceState g_fs;

void Ev(int code)
{
    if (g_fs.event_count < static_cast<int>(sizeof(g_fs.events) / sizeof(g_fs.events[0]))) {
        g_fs.events[g_fs.event_count++] = code;
    }
}

VOID *FsLookup(VOID *ctx, UINT32 id, VOID *task)
{
    (VOID)ctx;
    (VOID)task;
    for (int i = 0; i < g_fs.surf_count; ++i) {
        if (g_fs.surf[i].id == id) {
            if (g_fs.surf[i].live == 0) {
                g_fs.surf[i].live = 1;
                ++g_fs.live_surface;
            }
            ++g_fs.lookups;
            return &g_fs.surf[i];
        }
    }
    return nullptr;
}

VOID FsRelease(VOID *ctx, VOID *surface)
{
    (VOID)ctx;
    Ev(kEvReleaseSurface);
    FakeSurf *s = static_cast<FakeSurf *>(surface);
    if (s != nullptr && s->live != 0) {
        s->live = 0;
        --g_fs.live_surface;
    }
    ++g_fs.releases;
}

INT32 FsLock(VOID *ctx, VOID *surface, UINT32 options)
{
    (VOID)ctx;
    (VOID)surface;
    (VOID)options;
    ++g_fs.lock_calls;
    if (g_fs.fail_lock != 0) {
        return -1;
    }
    ++g_fs.lock_depth;
    return 0;
}

INT32 FsUnlock(VOID *ctx, VOID *surface, UINT32 options)
{
    (VOID)ctx;
    (VOID)surface;
    (VOID)options;
    ++g_fs.unlock_calls;
    --g_fs.lock_depth;
    return 0;
}

VOID *FsGetMemDesc(VOID *ctx, VOID *surface)
{
    (VOID)ctx;
    return surface;
}

INT32 FsMapMemDesc(VOID *ctx, VOID *mem_desc, VOID **out_map, UINT8 **out_va, UINT32 *out_size)
{
    (VOID)ctx;
    FakeSurf *s = static_cast<FakeSurf *>(mem_desc);
    if (s == nullptr || g_fs.fail_map != 0) {
        return -5;
    }
    ++g_fs.map_calls;
    ++g_fs.live_map;
    *out_map = s;
    *out_va = s->va;
    *out_size = s->size;
    return 0;
}

VOID FsUnmapMemDesc(VOID *ctx, VOID *mem_map, VOID *mem_desc)
{
    (VOID)ctx;
    (VOID)mem_map;
    (VOID)mem_desc;
    Ev(kEvUnmapMemDesc);
    ++g_fs.unmap_calls;
    --g_fs.live_map;
}

INT32 FsQueryGeometry(VOID *ctx, VOID *surface, MappedSurface *out)
{
    (VOID)ctx;
    FakeSurf *s = static_cast<FakeSurf *>(surface);
    if (s == nullptr || g_fs.fail_geom != 0) {
        return -6;
    }
    ++g_fs.geom_calls;
    out->width = s->width;
    out->height = s->height;
    out->pixel_format = s->pixel_format;
    out->plane_count = s->plane_count;
    out->planes[0] = s->planes[0];
    out->planes[1] = s->planes[1];
    return 0;
}

/* v152：IOSurface 的 4 KB 物理页表。形状与内核侧 getPhysicalSegment 循环一致：页数 =
 * ceil(size/4096)，PA 是合成的（4 KB 对齐、非 0），这样 BuildZeroCopyPaTable 的全部校验
 * 都会真实执行。host 上失败即返回负值 —— 核据此整体回退 memcpy，绝不拿半张页表去映射。 */
INT32 FsGetPhysPages(VOID *ctx, VOID *mem_desc, UINT64 *out_pas, UINT32 cap_pages,
                     UINT32 *out_count)
{
    (VOID)ctx;
    FakeSurf *s = static_cast<FakeSurf *>(mem_desc);
    if (s == nullptr || out_pas == nullptr || out_count == nullptr) {
        return -1;
    }
    ++g_fs.phys_pages_calls;
    const UINT32 pages = (s->size + 4095u) / 4096u;
    if (cap_pages < pages) {
        return -1;
    }
    for (UINT32 i = 0u; i < pages; ++i) {
        out_pas[i] = 0x00100000ull + static_cast<UINT64>(i) * 0x1000ull;
    }
    *out_count = pages;
    return 0;
}

/* v152：首次把 surface 交给 IRIS2 之前的 dc civac。事件序列里必须出现在 SMMU 映射之前。 */
VOID FsCacheInvClean(VOID *ctx, VOID *va, UINT32 len)
{
    (VOID)ctx;
    (VOID)va;
    (VOID)len;
    ++g_fs.inv_clean_calls;
    Ev(kEvCacheInvClean);
}

/* ------------------------------------------------------------------ *
 * 假 backend（IRIS2 解码器）
 * ------------------------------------------------------------------ */
struct FakeBackendState {
    int      open_calls;
    int      decode_calls;
    int      release_calls;
    int      flush_calls;
    int      close_calls;
    int      notify_calls;
    int      alloc_calls;
    int      free_calls;
    int      cache_clean_calls;
    int      log_calls;
    /* v152 zero-copy hooks (only installed when g_with_zc is set). */
    int      map_calls;          /* map_surface_iova calls */
    int      unmap_calls;        /* unmap_surface_iova calls */
    int      ext_decode_calls;   /* decode_frame_external calls */
    int      fail_map;           /* 1 => map_surface_iova refuses (incompatible surface) */
    int      ext_rc;             /* 0 => decode_frame_external succeeds; else this code */
    UINT32   map_coded_w;
    UINT32   map_coded_h;
    UINT32   map_iova;
    UINT32   map_pages;
    UINT32   map_bytes;
    UINT32   last_unmap_iova;
    UINT32   last_unmap_pages;
    UINT32   last_ext_iova;
    UINT32   last_ext_size;
    UINT32   ext_frame_index;
    UINT32   ext_out_w;
    UINT32   ext_out_h;
    const MappedSurface *last_map_surface;
    UINT32   session_id;
    int      fail_open;
    int      fail_decode;
    int      bad_geometry;
    int      expect_prefix;
    int      prefix_ok;
    int      start_codes;
    int      allow_alloc;
    UINT32   last_annexb_len;
    UINT32   last_frame_index;
    UINT32   last_cookie;
    UINT32   cookie_seq;
    UINT32   open_codec;
    UINT32   open_width;
    UINT32   open_height;
    UINT64   n_frame;
    UINT64   n_status;
    UINT64   n_slot;
    UINT8   *src;
    UINT32   src_size;
    UINT32   src_stride;
    UINT32   src_scanlines;
    UINT32   width;
    UINT32   height;
    /* v143 per-stage trace capture: the on_frame_perf thunk records the last frame it was
     * handed plus a running sum, so the test can assert both the per-frame numbers and that the
     * callback is invoked exactly once per completed frame. */
    int      perf_calls;
    UINT32   perf_frame_index;
    UINT32   perf_annexb_us;
    UINT32   perf_decode_us;
    UINT32   perf_copy_us;
    UINT32   perf_dirty_us;
    UINT32   perf_total_us;
    UINT32   perf_annexb_sum;
    UINT32   perf_decode_sum;
    UINT32   perf_copy_sum;
    UINT32   perf_dirty_sum;
    UINT32   perf_total_sum;
};

FakeBackendState g_fb;

/* v143 deterministic stepping clock. Every `now_us` call consumes the next scripted value, so the
 * five samples HandleDecodeFrame takes (t0..t4) are exactly the numbers the test wrote down --
 * independent of the real clock, of wall time and of how long a stage actually took. */
enum { kClockScriptLen = 16u };

UINT64 g_clock_script[kClockScriptLen];
UINT32 g_clock_count;
UINT32 g_clock_calls;
/* 1 = this test's backend injects now_us/on_frame_perf; 0 = the default backend every other test
 * uses (both pointers null, i.e. the pre-v143 behaviour). */
int g_with_perf;
/* v152：本测试是否安装零拷贝三钩子。`g_zc_request` 是一次性请求：InitFakes() 把它搬进
 * g_with_zc 并清零，所以新用例在 BootAndCreate() 之前置 1 即可，其余用例保持 0，
 * 既有的 decode_frame + CopyIris2Nv12ToSurface 断言逐字节不变。 */
int g_with_zc;
int g_zc_request;

UINT64 FbNowUs(VOID *ctx)
{
    (VOID)ctx;
    const UINT32 i = g_clock_calls;
    ++g_clock_calls;
    if (i < g_clock_count) {
        return g_clock_script[i];
    }
    return (g_clock_count != 0u) ? g_clock_script[g_clock_count - 1u] : 0ull;
}

VOID FbFramePerf(VOID *ctx, UINT32 frame_index, UINT32 annexb_us, UINT32 decode_us,
                 UINT32 copy_us, UINT32 dirty_us, UINT32 total_us)
{
    (VOID)ctx;
    ++g_fb.perf_calls;
    g_fb.perf_frame_index = frame_index;
    g_fb.perf_annexb_us = annexb_us;
    g_fb.perf_decode_us = decode_us;
    g_fb.perf_copy_us = copy_us;
    g_fb.perf_dirty_us = dirty_us;
    g_fb.perf_total_us = total_us;
    g_fb.perf_annexb_sum += annexb_us;
    g_fb.perf_decode_sum += decode_us;
    g_fb.perf_copy_sum += copy_us;
    g_fb.perf_dirty_sum += dirty_us;
    g_fb.perf_total_sum += total_us;
}

UINT32 CountStartCodes(const UINT8 *p, UINT32 len)
{
    UINT32 n = 0;
    for (UINT32 i = 0; i + 3u <= len; ++i) {
        if (p[i] == 0u && p[i + 1u] == 0u && p[i + 2u] == 1u) {
            ++n;
        }
    }
    return n;
}

INT32 FbOpen(VOID *ctx, UINT32 codec_type, UINT32 width, UINT32 height, UINT32 *out_session_id)
{
    (VOID)ctx;
    ++g_fb.open_calls;
    g_fb.open_codec = codec_type;
    g_fb.open_width = width;
    g_fb.open_height = height;
    if (g_fb.fail_open != 0) {
        return -5;
    }
    *out_session_id = g_fb.session_id;
    return 0;
}

INT32 FbDecode(VOID *ctx, const UINT8 *annexb, UINT32 annexb_len, UINT32 frame_index,
               DecodedNv12View *out_frame)
{
    (VOID)ctx;
    ++g_fb.decode_calls;
    g_fb.last_annexb_len = annexb_len;
    g_fb.last_frame_index = frame_index;
    g_fb.start_codes = static_cast<int>(CountStartCodes(annexb, annexb_len));
    if (g_fb.expect_prefix != 0) {
        g_fb.prefix_ok = (annexb_len >= 4u && annexb[0] == 0u && annexb[1] == 0u &&
                          annexb[2] == 0u && annexb[3] == 1u) ? 1 : 0;
    }
    if (g_fb.fail_decode != 0) {
        return -7;
    }
    ++g_fb.cookie_seq;
    g_fb.last_cookie = g_fb.cookie_seq;
    out_frame->va = g_fb.src;
    out_frame->size = g_fb.src_size;
    out_frame->y_stride = g_fb.src_stride;
    out_frame->y_scanlines = g_fb.src_scanlines;
    out_frame->width = g_fb.width;
    out_frame->height = g_fb.height;
    if (g_fb.bad_geometry != 0) {
        out_frame->width = g_fb.width + 1u;   /* 奇数宽 → 拷贝必须失败 */
    }
    out_frame->cookie = g_fb.cookie_seq;
    return 0;
}

VOID FbRelease(VOID *ctx, UINT32 cookie)
{
    (VOID)ctx;
    ++g_fb.release_calls;
    g_fb.last_cookie = cookie;
}

INT32 FbFlush(VOID *ctx)
{
    (VOID)ctx;
    ++g_fb.flush_calls;
    return 0;
}

VOID FbClose(VOID *ctx)
{
    (VOID)ctx;
    ++g_fb.close_calls;
}

VOID FbNotify(VOID *ctx, UINT64 frame_number, UINT64 status, UINT64 slot)
{
    (VOID)ctx;
    ++g_fb.notify_calls;
    g_fb.n_frame = frame_number;
    g_fb.n_status = status;
    g_fb.n_slot = slot;
}

VOID FbCacheClean(VOID *ctx, VOID *va, UINT32 len)
{
    (VOID)ctx;
    (VOID)va;
    (VOID)len;
    ++g_fb.cache_clean_calls;
}

UINT8 *FbAlloc(VOID *ctx, UINT32 bytes)
{
    (VOID)ctx;
    ++g_fb.alloc_calls;
    return static_cast<UINT8 *>(std::malloc(bytes));
}

VOID FbFree(VOID *ctx, UINT8 *ptr, UINT32 bytes)
{
    (VOID)ctx;
    (VOID)bytes;
    ++g_fb.free_calls;
    std::free(ptr);
}

VOID FbLog(VOID *ctx, const CHAR8 *msg)
{
    (VOID)ctx;
    (VOID)msg;
    ++g_fb.log_calls;
}

/* v152 zero-copy backend mocks. They record exactly the calls the core makes, which is what lets
 * the tests assert (a) one mapping per (slot, coded size) rather than one per frame, (b) the
 * automatic fallback when the planner refuses a surface, and (c) the release ORDER via g_fs's
 * event log. */
INT32 FbMapSurfaceIova(VOID *ctx, const MappedSurface *s, UINT32 coded_w, UINT32 coded_h,
                       UINT32 *out_iova, UINT32 *out_pages, UINT32 *out_bytes)
{
    (VOID)ctx;
    ++g_fb.map_calls;
    g_fb.map_coded_w = coded_w;
    g_fb.map_coded_h = coded_h;
    g_fb.last_map_surface = s;
    if (g_fb.fail_map != 0) {
        return -7;   /* kD5500ErrUnsupported-ish: the core only checks != 0 */
    }
    g_fb.map_iova = 0x30000000u + static_cast<UINT32>(g_fb.map_calls) * 0x1000u;
    g_fb.map_pages = 36u;
    g_fb.map_bytes = g_fb.map_pages * 4096u;
    *out_iova = g_fb.map_iova;
    *out_pages = g_fb.map_pages;
    *out_bytes = g_fb.map_bytes;
    return 0;
}

VOID FbUnmapSurfaceIova(VOID *ctx, UINT32 iova, UINT32 pages)
{
    (VOID)ctx;
    ++g_fb.unmap_calls;
    g_fb.last_unmap_iova = iova;
    g_fb.last_unmap_pages = pages;
    Ev(kEvUnmapIova);
}

INT32 FbDecodeExternal(VOID *ctx, const UINT8 *annexb, UINT32 annexb_len, UINT32 frame_index,
                       UINT32 ext_iova, UINT32 ext_size, UINT32 *out_w, UINT32 *out_h)
{
    (VOID)ctx;
    (VOID)annexb;
    (VOID)annexb_len;
    ++g_fb.ext_decode_calls;
    g_fb.last_ext_iova = ext_iova;
    g_fb.last_ext_size = ext_size;
    g_fb.ext_frame_index = frame_index;
    if (g_fb.ext_rc != 0) {
        return g_fb.ext_rc;
    }
    g_fb.ext_out_w = (g_fb.width != 0u) ? g_fb.width : 64u;
    g_fb.ext_out_h = (g_fb.height != 0u) ? g_fb.height : 32u;
    if (out_w != nullptr) *out_w = g_fb.ext_out_w;
    if (out_h != nullptr) *out_h = g_fb.ext_out_h;
    return 0;
}

/* ------------------------------------------------------------------ *
 * 静态缓冲区（BSS，无动态初始化）
 * ------------------------------------------------------------------ */
enum : UINT32 {
    /* v141：ring 公式的 1 MiB 只是**下限**，真实 1080x1920 是 0x3F4800。这里留到
     * 4 MiB + 余量，才能用真实几何跑 sel0/sel2（0x3F4800 + 0x10000 < 0x420000）。 */
    kRingBufSize = 0x420000u,
    kPixelBufSize = 0x10000u,
    kNv12SrcSize = 512u * 512u + 512u * 256u,
    kSurfRingId = 1u,
    kSurfPixAId = 2u,
    kSurfPixBId = 3u,
    /* v152: the zero-copy target surface (slot 3). 320x240 coded ⇒ NV12_128 needs 36 pages:
     * stride 384, Y 24 pages (98304 B) + UV 12 pages (49152 B), and the surface is exactly
     * 36 pages so both segments are seamless (no dummy pages). */
    kSurfZcId = 4u,
    kZcPixelW = 320u,
    kZcPixelH = 240u,
    kZcPixelBufSize = 147456u,
    kFrameWidth = 64u,
    kFrameHeight = 32u
};

UINT8 g_ring[kRingBufSize];
UINT8 g_pix_a[kPixelBufSize];
UINT8 g_pix_b[kPixelBufSize];
UINT8 g_nv12[kNv12SrcSize];
UINT8 g_pix_zc[kZcPixelBufSize];

int                g_allow_alloc = 1;

SurfaceOps         g_ops;
SurfaceBridge      g_bridge;
AppleD5500Session  g_sess;

/* 把 fake surface 表项填好。type: 0 = ring（平面无意义），1 = 像素（NV12 两平面）。 */
void ConfigureSurf(int slot, UINT32 id, UINT8 *va, UINT32 size, int is_pixel, UINT32 w, UINT32 h)
{
    FakeSurf &s = g_fs.surf[slot];
    s.id = id;
    s.va = va;
    s.size = size;
    s.width = w;
    s.height = h;
    s.pixel_format = kSurfaceNv12PixelFormat;
    s.live = 0;
    if (is_pixel != 0) {
        s.plane_count = 2u;
        s.planes[0].width = w;
        s.planes[0].height = h;
        s.planes[0].bytes_per_row = w;
        s.planes[0].offset = 0u;
        s.planes[0].alloc_size = w * h;
        s.planes[1].width = w;
        s.planes[1].height = h / 2u;
        s.planes[1].bytes_per_row = w;
        s.planes[1].offset = w * h;
        s.planes[1].alloc_size = w * (h / 2u);
    } else {
        s.plane_count = 1u;
        s.planes[0].width = 4096u;
        s.planes[0].height = size / 4096u;
        s.planes[0].bytes_per_row = 4096u;
        s.planes[0].offset = 0u;
        s.planes[0].alloc_size = size;
    }
}

void InitFakes(UINT32 ring_size)
{
    std::memset(&g_fs, 0, sizeof(g_fs));
    std::memset(&g_fb, 0, sizeof(g_fb));
    /* v152: consume the one-shot zero-copy request (see g_zc_request). */
    g_with_zc = g_zc_request;
    g_zc_request = 0;
    for (UINT32 i = 0u; i < kClockScriptLen; ++i) {
        g_clock_script[i] = 0ull;
    }
    g_clock_count = 0u;
    g_clock_calls = 0u;
    std::memset(g_pix_a, 0, sizeof(g_pix_a));
    std::memset(g_pix_b, 0, sizeof(g_pix_b));

    /* 512 对齐 stride 的 IRIS2 线性 NV12：Y 在 0，UV 在 512*512。 */
    for (UINT32 r = 0; r < 512u; ++r) {
        for (UINT32 c = 0; c < 512u; ++c) {
            g_nv12[r * 512u + c] = static_cast<UINT8>((r * 7u + c) & 0xFFu);
        }
    }
    for (UINT32 r = 0; r < 256u; ++r) {
        for (UINT32 c = 0; c < 512u; ++c) {
            g_nv12[512u * 512u + r * 512u + c] = static_cast<UINT8>((r * 3u + c + 128u) & 0xFFu);
        }
    }

    g_fb.session_id = 0x1234u;
    g_fb.expect_prefix = 1;
    g_fb.allow_alloc = g_allow_alloc;
    g_fb.src = g_nv12;
    g_fb.src_size = kNv12SrcSize;
    g_fb.src_stride = 512u;
    g_fb.src_scanlines = 512u;
    g_fb.width = kFrameWidth;
    g_fb.height = kFrameHeight;

    ConfigureSurf(0, kSurfRingId, g_ring, ring_size, 0, 0u, 0u);
    ConfigureSurf(1, kSurfPixAId, g_pix_a, kPixelBufSize, 1, kFrameWidth, kFrameHeight);
    ConfigureSurf(2, kSurfPixBId, g_pix_b, kPixelBufSize, 1, kFrameWidth, kFrameHeight);
    g_fs.surf_count = 3;
}

SurfaceOps MakeSurfaceOps()
{
    SurfaceOps o;
    std::memset(&o, 0, sizeof(o));
    o.lookup_surface = FsLookup;
    o.release_surface = FsRelease;
    o.device_lock = FsLock;
    o.device_unlock = FsUnlock;
    o.get_mem_desc = FsGetMemDesc;
    o.map_mem_desc = FsMapMemDesc;
    o.unmap_mem_desc = FsUnmapMemDesc;
    o.query_geometry = FsQueryGeometry;
    o.cache_clean = nullptr;
    o.ctx = &g_fs;
    /* v152: the two optional zero-copy callbacks. Both are safe for every existing test: nothing
     * calls them unless a session has the three backend hooks installed (g_with_zc). */
    o.get_phys_pages = FsGetPhysPages;
    o.cache_inv_clean = FsCacheInvClean;
    return o;
}

D5500BackendOps MakeBackend()
{
    D5500BackendOps b;
    std::memset(&b, 0, sizeof(b));
    b.ctx = &g_fb;
    b.open_session = FbOpen;
    b.decode_frame = FbDecode;
    b.release_frame = FbRelease;
    b.flush = FbFlush;
    b.close_session = FbClose;
    b.notify_async = FbNotify;
    b.cache_clean = FbCacheClean;
    b.alloc_scratch = (g_fb.allow_alloc != 0) ? FbAlloc : nullptr;
    b.free_scratch = (g_fb.allow_alloc != 0) ? FbFree : nullptr;
    b.log = FbLog;
    if (g_with_perf != 0) {
        b.now_us = FbNowUs;
        b.on_frame_perf = FbFramePerf;
    }
    if (g_with_zc != 0) {
        b.map_surface_iova = FbMapSurfaceIova;
        b.unmap_surface_iova = FbUnmapSurfaceIova;
        b.decode_frame_external = FbDecodeExternal;
    }
    return b;
}

INT32 BootSession(UINT8 *scratch, UINT32 cap)
{
    g_ops = MakeSurfaceOps();
    const INT32 brc = g_bridge.Init(&g_ops);
    if (brc != kSurfaceOk) {
        return brc;
    }
    D5500BackendOps b = MakeBackend();
    return g_sess.Init(&g_bridge, b, scratch, cap);
}

/* ------------------------------------------------------------------ *
 * ABI 构造助手
 * ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ *
 * v144：真实 SPS 构造器（位级；H.264 ITU-T §7.3.2.1.1 / HEVC §7.3.3.2.1）
 * ------------------------------------------------------------------ *
 * 从 v144 起 sel0 会**真的**解析 ring 里的第一个 SPS 并按能力表准入，所以测试夹具
 * 不能再是 `{0x67,0x42,0x00,0x1E}` 这种 4~6 字节的占位串（那样一开解析就是 0x136）。
 * 这里按标准逐语法元素生成合法 SPS，几何由 display 尺寸反推：
 *     coded = align16(display)（场编码 align32），crop 由两者之差算出
 * 于是每条用例的夹具与它自己的 codec/分辨率/chroma/位深/场编码一一对应。
 */
struct SpxSpec {
    UINT32 width;      /* 可见（display）宽 */
    UINT32 height;     /* 可见高 */
    UINT32 chroma;     /* chroma_format_idc: 0=4:0:0 1=4:2:0 2=4:2:2 3=4:4:4 */
    UINT32 bd;         /* bit_depth_*_minus8: 0 = 8bit, 2 = 10bit */
    UINT32 interlaced; /* 1 => H.264 frame_mbs_only=0（HEVC 无场编码，忽略） */
    UINT32 full_range; /* 1 => 带 VUI 且 video_full_range_flag=1 */
    UINT32 profile;    /* 0 = 按 chroma/bd 自动选，非 0 = 强制（H.264 profile_idc） */
};

SpxSpec Spec(UINT32 w, UINT32 h)
{
    SpxSpec s;
    s.width = w;
    s.height = h;
    s.chroma = 1u;
    s.bd = 0u;
    s.interlaced = 0u;
    s.full_range = 0u;
    s.profile = 0u;
    return s;
}

/* RBSP 位写入器：固定栈缓冲，写完补 rbsp_stop_one_bit + 0 对齐到字节。 */
struct BitSink {
    UINT8  buf[192];
    UINT32 bits;
};

void BitsZero(BitSink *s)
{
    std::memset(s->buf, 0, sizeof(s->buf));
    s->bits = 0u;
}

void PutBits(BitSink *s, UINT32 value, UINT32 n)
{
    for (UINT32 i = 0u; i < n; ++i) {
        const UINT32 bit = (value >> (n - 1u - i)) & 1u;
        const UINT32 byte = s->bits >> 3;
        const UINT32 shift = 7u - (s->bits & 7u);
        s->buf[byte] = static_cast<UINT8>(s->buf[byte] | (bit << shift));
        ++s->bits;
    }
}

void PutFlag(BitSink *s, UINT32 flag) { PutBits(s, (flag != 0u) ? 1u : 0u, 1u); }

/* ue(v)：len = floor(log2(v+1))+1 个位，先 (len-1) 个 0 再写 len 位的 (v+1)。 */
void PutUe(BitSink *s, UINT32 v)
{
    UINT32 len = 0u;
    const UINT32 x = v + 1u;
    while ((x >> len) != 0u) {
        ++len;
    }
    PutBits(s, 0u, len - 1u);
    PutBits(s, x, len);
}

UINT32 BitsFinish(BitSink *s)
{
    PutFlag(s, 1u);                          /* rbsp_stop_one_bit */
    while ((s->bits & 7u) != 0u) {
        PutFlag(s, 0u);
    }
    return s->bits >> 3;
}

/* RBSP -> EBSP：`00 00 {00|01|02|03}` 之后插一个 03（H.264 §7.4.1 / HEVC §7.4.2）。
 * 返回写入 dst 的总字节数（含 NAL 头，不含 start code）。 */
UINT32 EmitNal(UINT8 *dst, const UINT8 *hdr, UINT32 hdr_len, const UINT8 *rbsp, UINT32 rbsp_len)
{
    UINT32 n = 0u;
    UINT32 zeros = 0u;
    std::memcpy(dst, hdr, hdr_len);
    n = hdr_len;
    for (UINT32 i = 0u; i < rbsp_len; ++i) {
        const UINT8 b = rbsp[i];
        if (zeros >= 2u && b <= 3u) {
            dst[n++] = 0x03u;
            zeros = 0u;
        }
        dst[n++] = b;
        zeros = (b == 0u) ? (zeros + 1u) : 0u;
    }
    return n;
}

UINT32 AlignUp(UINT32 v, UINT32 a) { return ((v + a - 1u) / a) * a; }

/* H.264 SPS NAL（含 1 字节 NAL 头），返回 NAL 字节数。 */
UINT32 MakeH264Sps(UINT8 *dst, const SpxSpec &spec)
{
    BitSink sink;
    const UINT32 sub_w = (spec.chroma == 1u || spec.chroma == 2u) ? 2u : 1u;
    const UINT32 sub_h = (spec.chroma == 1u) ? 2u : 1u;
    const UINT32 align = (spec.interlaced != 0u) ? 32u : 16u;
    const UINT32 coded_w = AlignUp(spec.width, align);
    const UINT32 coded_h = AlignUp(spec.height, align);
    const UINT32 crop_unit_y = sub_h * ((spec.interlaced != 0u) ? 2u : 1u);
    const UINT32 crop_r = (coded_w - spec.width) / sub_w;
    const UINT32 crop_b = (coded_h - spec.height) / crop_unit_y;
    UINT32 profile = spec.profile;
    const UINT32 map_units = (coded_h >> 4) / ((spec.interlaced != 0u) ? 2u : 1u);

    if (profile == 0u) {
        profile = (spec.chroma != 1u || spec.bd != 0u) ? 100u : 66u;   /* High / Baseline */
    }
    if (profile >= 100u && profile != 100u) {
        /* High10/High422/High444 只是让 profile 与 chroma/bd 对得上，解析器不依赖它。 */
        profile = (spec.chroma == 2u) ? 122u : ((spec.chroma == 3u) ? 244u : profile);
    }

    BitsZero(&sink);
    PutBits(&sink, profile, 8u);             /* profile_idc */
    PutBits(&sink, 0u, 8u);                  /* constraint_set0..5 + reserved_zero_2bits */
    PutBits(&sink, 30u, 8u);                 /* level_idc = 3.0 */
    PutUe(&sink, 0u);                        /* seq_parameter_set_id */
    if (profile >= 100u) {                   /* §7.3.2.1.1：High 家族才带这一组 */
        PutUe(&sink, spec.chroma);           /* chroma_format_idc */
        if (spec.chroma == 3u) {
            PutFlag(&sink, 0u);              /* separate_colour_plane_flag */
        }
        PutUe(&sink, spec.bd);               /* bit_depth_luma_minus8 */
        PutUe(&sink, spec.bd);               /* bit_depth_chroma_minus8 */
        PutFlag(&sink, 0u);                  /* qpprime_y_zero_transform_bypass_flag */
        PutFlag(&sink, 0u);                  /* seq_scaling_matrix_present_flag */
    }
    PutUe(&sink, 0u);                        /* log2_max_frame_num_minus4 */
    PutUe(&sink, 0u);                        /* pic_order_cnt_type = 0 */
    PutUe(&sink, 0u);                        /* log2_max_pic_order_cnt_lsb_minus4 */
    PutUe(&sink, 1u);                        /* max_num_ref_frames */
    PutFlag(&sink, 0u);                      /* gaps_in_frame_num_value_allowed_flag */
    PutUe(&sink, (coded_w >> 4) - 1u);       /* pic_width_in_mbs_minus1 */
    PutUe(&sink, map_units - 1u);            /* pic_height_in_map_units_minus1 */
    PutFlag(&sink, (spec.interlaced != 0u) ? 0u : 1u);   /* frame_mbs_only_flag */
    if (spec.interlaced != 0u) {
        PutFlag(&sink, 0u);                  /* mb_adaptive_frame_field_flag */
    }
    PutFlag(&sink, 1u);                      /* direct_8x8_inference_flag */
    const UINT32 crop_flag = (crop_r != 0u || crop_b != 0u) ? 1u : 0u;
    PutFlag(&sink, crop_flag);               /* frame_cropping_flag */
    if (crop_flag != 0u) {
        PutUe(&sink, 0u);                    /* frame_crop_left_offset */
        PutUe(&sink, crop_r);                /* frame_crop_right_offset */
        PutUe(&sink, 0u);                    /* frame_crop_top_offset */
        PutUe(&sink, crop_b);                /* frame_crop_bottom_offset */
    }
    PutFlag(&sink, (spec.full_range != 0u) ? 1u : 0u);   /* vui_parameters_present_flag */
    if (spec.full_range != 0u) {
        PutFlag(&sink, 0u);                  /* aspect_ratio_info_present_flag */
        PutFlag(&sink, 0u);                  /* overscan_info_present_flag */
        PutFlag(&sink, 1u);                  /* video_signal_type_present_flag */
        PutBits(&sink, 5u, 3u);              /* video_format = 5 (unspecified) */
        PutFlag(&sink, 1u);                  /* video_full_range_flag */
    }
    const UINT32 rbsp_len = BitsFinish(&sink);
    static const UINT8 hdr[1] = { 0x67u };   /* nal_ref_idc=3, nal_unit_type=7 (SPS) */
    return EmitNal(dst, hdr, 1u, sink.buf, rbsp_len);
}

/* HEVC SPS NAL（含 2 字节 NAL 头），返回 NAL 字节数。
 * v152：force_coded_w/h 非 0 时显式指定 pic_width/height_in_luma_samples（0 = 按显示尺寸
 * align16 推导）。真机 9 号机的 4K HEVC 就是 coded 3840x2176 + conf_win_bottom 16 行 ⇒
 * 显示 2160，而旧夹具只能生成 coded==显示，测不出 open_session 收到哪个尺寸。 */
UINT32 MakeHevcSpsEx(UINT8 *dst, const SpxSpec &spec, UINT32 force_coded_w,
                     UINT32 force_coded_h)
{
    BitSink sink;
    const UINT32 sub_w = (spec.chroma == 1u || spec.chroma == 2u) ? 2u : 1u;
    const UINT32 sub_h = (spec.chroma == 1u) ? 2u : 1u;
    const UINT32 coded_w = (force_coded_w != 0u) ? force_coded_w : AlignUp(spec.width, 16u);
    const UINT32 coded_h = (force_coded_h != 0u) ? force_coded_h : AlignUp(spec.height, 16u);
    const UINT32 conf_r = (coded_w - spec.width) / sub_w;
    const UINT32 conf_b = (coded_h - spec.height) / sub_h;
    const UINT32 profile = (spec.bd == 0u) ? 1u : 2u;   /* 1 = Main, 2 = Main10 */
    const UINT32 compat = static_cast<UINT32>(1u) << (31u - profile);
    const UINT32 conf_flag = (conf_r != 0u || conf_b != 0u) ? 1u : 0u;

    BitsZero(&sink);
    PutBits(&sink, 0u, 4u);                  /* sps_video_parameter_set_id */
    PutBits(&sink, 0u, 3u);                  /* sps_max_sub_layers_minus1 = 0 */
    PutFlag(&sink, 1u);                      /* sps_temporal_id_nesting_flag */
    /* profile_tier_level(profilePresentFlag=1, maxNumSubLayersMinus1=0) */
    PutBits(&sink, 0u, 2u);                  /* general_profile_space */
    PutFlag(&sink, 0u);                      /* general_tier_flag */
    PutBits(&sink, profile, 5u);             /* general_profile_idc */
    PutBits(&sink, compat, 32u);             /* general_profile_compatibility_flag[32] */
    PutBits(&sink, 8u, 4u);                  /* progressive=1/interlaced=0/non_packed=0/frame_only=0 */
    PutBits(&sink, 0u, 44u);                 /* 43 个 constraint flag + reserved_zero_bit */
    PutBits(&sink, 120u, 8u);                /* general_level_idc = 4.0 */
    PutUe(&sink, 0u);                        /* sps_seq_parameter_set_id */
    PutUe(&sink, spec.chroma);               /* chroma_format_idc */
    if (spec.chroma == 3u) {
        PutFlag(&sink, 0u);                  /* separate_colour_plane_flag */
    }
    PutUe(&sink, coded_w);                   /* pic_width_in_luma_samples */
    PutUe(&sink, coded_h);                   /* pic_height_in_luma_samples */
    PutFlag(&sink, conf_flag);               /* conformance_window_flag */
    if (conf_flag != 0u) {
        PutUe(&sink, 0u);                    /* conf_win_left_offset */
        PutUe(&sink, conf_r);                /* conf_win_right_offset */
        PutUe(&sink, 0u);                    /* conf_win_top_offset */
        PutUe(&sink, conf_b);                /* conf_win_bottom_offset */
    }
    PutUe(&sink, spec.bd);                   /* bit_depth_luma_minus8 */
    PutUe(&sink, spec.bd);                   /* bit_depth_chroma_minus8 */
    PutUe(&sink, 4u);                        /* log2_max_pic_order_cnt_lsb_minus4 */
    /* 尾部（解析器尽力而为，但这里按标准写全） */
    PutFlag(&sink, 0u);                      /* sps_sub_layer_ordering_info_present_flag */
    PutUe(&sink, 4u);                        /* sps_max_dec_pic_buffering_minus1[0] */
    PutUe(&sink, 0u);                        /* sps_max_num_reorder_pics[0] */
    PutUe(&sink, 0u);                        /* sps_max_latency_increase_plus1[0] */
    PutUe(&sink, 0u);                        /* log2_min_luma_coding_block_size_minus3 */
    PutUe(&sink, 3u);                        /* log2_diff_max_min_luma_coding_block_size */
    PutUe(&sink, 0u);                        /* log2_min_luma_transform_block_size_minus2 */
    PutUe(&sink, 3u);                        /* log2_diff_max_min_luma_transform_block_size */
    PutUe(&sink, 0u);                        /* max_transform_hierarchy_depth_inter */
    PutUe(&sink, 0u);                        /* max_transform_hierarchy_depth_intra */
    PutFlag(&sink, 0u);                      /* scaling_list_enabled_flag */
    PutFlag(&sink, 1u);                      /* amp_enabled_flag */
    PutFlag(&sink, 1u);                      /* sample_adaptive_offset_enabled_flag */
    PutFlag(&sink, 0u);                      /* pcm_enabled_flag */
    PutUe(&sink, 0u);                        /* num_short_term_ref_pic_sets */
    PutFlag(&sink, 0u);                      /* long_term_ref_pics_present_flag */
    PutFlag(&sink, 1u);                      /* sps_temporal_mvp_enabled_flag */
    PutFlag(&sink, 1u);                      /* strong_intra_smoothing_enabled_flag */
    PutFlag(&sink, (spec.full_range != 0u) ? 1u : 0u);   /* vui_parameters_present_flag */
    if (spec.full_range != 0u) {
        PutFlag(&sink, 0u);                  /* aspect_ratio_info_present_flag */
        PutFlag(&sink, 0u);                  /* overscan_info_present_flag */
        PutFlag(&sink, 1u);                  /* video_signal_type_present_flag */
        PutBits(&sink, 5u, 3u);              /* video_format */
        PutFlag(&sink, 1u);                  /* video_full_range_flag */
    }
    const UINT32 rbsp_len = BitsFinish(&sink);
    static const UINT8 hdr[2] = { 0x42u, 0x01u };   /* nal_unit_type=33 (SPS), layer 0, tid+1=1 */
    return EmitNal(dst, hdr, 2u, sink.buf, rbsp_len);
}

/* avcC（Format B：8 字节头 + 1 SPS + 1 PPS）。out_sps_len 回传 SPS NAL 长度。 */
UINT32 BuildAvcC(UINT8 *dst, const SpxSpec &spec, UINT32 *out_sps_len)
{
    static const UINT8 pps[] = { 0x68, 0xCE, 0x3C, 0x80 };
    UINT8 sps[192];
    const UINT32 sps_len = MakeH264Sps(sps, spec);
    UINT32 profile = spec.profile;
    UINT32 n = 0u;

    if (profile == 0u) {
        profile = (spec.chroma != 1u || spec.bd != 0u) ? 100u : 66u;
    }
    if (out_sps_len != nullptr) {
        *out_sps_len = sps_len;
    }
    dst[n++] = 1u;                                       /* configurationVersion */
    dst[n++] = static_cast<UINT8>(profile);              /* AVCProfileIndication */
    dst[n++] = 0x00u;                                    /* profile_compatibility */
    dst[n++] = 0x1Eu;                                    /* AVCLevelIndication */
    dst[n++] = 0xFFu;                                    /* lengthSizeMinusOne = 3 → 4 字节 */
    dst[n++] = 0xE1u;                                    /* numOfSps = 1 */
    dst[n++] = static_cast<UINT8>((sps_len >> 8) & 0xFFu);
    dst[n++] = static_cast<UINT8>(sps_len & 0xFFu);
    std::memcpy(dst + n, sps, sps_len);
    n += sps_len;
    dst[n++] = 1u;                                       /* numOfPps = 1 */
    dst[n++] = 0u;
    dst[n++] = static_cast<UINT8>(sizeof(pps));
    std::memcpy(dst + n, pps, sizeof(pps));
    n += static_cast<UINT32>(sizeof(pps));
    return n;
}

/* hvcC（Format B）：23 字节头 + VPS/SPS/PPS 三个数组。
 * v152：coded_w/h 非 0 时 SPS 的 pic_width/height_in_luma_samples 用它们（显示尺寸仍由
 * spec 的 conf_win 表达），0 = 原来的 align16 推导。 */
UINT32 BuildHvcCEx(UINT8 *dst, const SpxSpec &spec, UINT32 coded_w, UINT32 coded_h,
                   UINT32 *out_vps_len, UINT32 *out_sps_len)
{
    static const UINT8 vps[] = { 0x40, 0x01, 0x0C, 0x01, 0x60, 0x00 };
    static const UINT8 pps[] = { 0x44, 0x01, 0xC0 };
    UINT8 sps[192];
    const UINT32 sps_len = MakeHevcSpsEx(sps, spec, coded_w, coded_h);
    UINT32 n = 0u;
    const UINT32 profile = (spec.bd == 0u) ? 1u : 2u;

    if (out_vps_len != nullptr) {
        *out_vps_len = static_cast<UINT32>(sizeof(vps));
    }
    if (out_sps_len != nullptr) {
        *out_sps_len = sps_len;
    }
    dst[n++] = 1u;                                       /* configurationVersion */
    dst[n++] = static_cast<UINT8>(profile & 0x1Fu);      /* profile_space/tier/profile_idc */
    for (int i = 0; i < 4; ++i) { dst[n++] = 0u; }       /* compat flags */
    for (int i = 0; i < 6; ++i) { dst[n++] = 0u; }       /* constraint flags */
    dst[n++] = 0x5Au;                                    /* level_idc */
    dst[n++] = 0xF0u; dst[n++] = 0x00u;                  /* min_spatial_segmentation_idc */
    dst[n++] = 0xFCu;                                    /* parallelismType */
    dst[n++] = 0xFDu;                                    /* chromaFormat */
    dst[n++] = 0xF8u;                                    /* bitDepthLuma */
    dst[n++] = 0xF8u;                                    /* bitDepthChroma */
    dst[n++] = 0x00u; dst[n++] = 0x00u;                  /* avgFrameRate */
    dst[n++] = 0x0Fu;                                    /* lengthSizeMinusOne = 3 */
    dst[n++] = 3u;                                       /* numOfArrays */
    /* VPS */
    dst[n++] = 0xA0u; dst[n++] = 0u; dst[n++] = 1u;
    dst[n++] = 0u; dst[n++] = static_cast<UINT8>(sizeof(vps));
    std::memcpy(dst + n, vps, sizeof(vps)); n += static_cast<UINT32>(sizeof(vps));
    /* SPS */
    dst[n++] = 0xA1u; dst[n++] = 0u; dst[n++] = 1u;
    dst[n++] = static_cast<UINT8>((sps_len >> 8) & 0xFFu);
    dst[n++] = static_cast<UINT8>(sps_len & 0xFFu);
    std::memcpy(dst + n, sps, sps_len); n += sps_len;
    /* PPS */
    dst[n++] = 0xA2u; dst[n++] = 0u; dst[n++] = 1u;
    dst[n++] = 0u; dst[n++] = static_cast<UINT8>(sizeof(pps));
    std::memcpy(dst + n, pps, sizeof(pps)); n += static_cast<UINT32>(sizeof(pps));
    return n;
}

UINT32 BuildHvcC(UINT8 *dst, const SpxSpec &spec, UINT32 *out_vps_len, UINT32 *out_sps_len)
{
    return BuildHvcCEx(dst, spec, 0u, 0u, out_vps_len, out_sps_len);
}

/* v140 Format C：ring 里是裸长度前缀 [4B len][SPS][4B len][PPS]，没有任何 avcC 封装。
 * v144 起 SPS 是真实生成的那一份（长度随几何变化），PPS 仍是 4 字节占位。 */
UINT32 BuildLengthPrefixed44(UINT8 *dst, const SpxSpec &spec, UINT32 *out_sps_len)
{
    static const UINT8 pps[] = { 0x68, 0xCE, 0x3C, 0x80 };
    UINT8 sps[192];
    const UINT32 sps_len = MakeH264Sps(sps, spec);
    UINT32 n = 0u;

    if (out_sps_len != nullptr) {
        *out_sps_len = sps_len;
    }
    dst[n++] = static_cast<UINT8>((sps_len >> 24) & 0xFFu);
    dst[n++] = static_cast<UINT8>((sps_len >> 16) & 0xFFu);
    dst[n++] = static_cast<UINT8>((sps_len >> 8) & 0xFFu);
    dst[n++] = static_cast<UINT8>(sps_len & 0xFFu);
    std::memcpy(dst + n, sps, sps_len);
    n += sps_len;
    dst[n++] = 0u; dst[n++] = 0u; dst[n++] = 0u;
    dst[n++] = static_cast<UINT8>(sizeof(pps));
    std::memcpy(dst + n, pps, sizeof(pps));
    n += static_cast<UINT32>(sizeof(pps));
    return n;
}

UINT32 AppendAvccNal(UINT8 *dst, UINT32 off, const UINT8 *nal, UINT32 len)
{
    dst[off + 0u] = static_cast<UINT8>((len >> 24) & 0xFFu);
    dst[off + 1u] = static_cast<UINT8>((len >> 16) & 0xFFu);
    dst[off + 2u] = static_cast<UINT8>((len >> 8) & 0xFFu);
    dst[off + 3u] = static_cast<UINT8>(len & 0xFFu);
    std::memcpy(dst + off + 4u, nal, len);
    return off + 4u + len;
}

void FillCreate(abi::CreateDecodeDeviceIn *in, UINT32 w, UINT32 h, UINT8 codec,
                UINT32 nal_len, UINT32 init_bytes, UINT32 ring_id, UINT32 hi8)
{
    Zero(*in);
    in->width = w;
    in->heightAligned16 = (h + 15u) & ~15u;
    in->streamInitBytesAndNalLen = (init_bytes & 0x00FFFFFFu) | ((hi8 & 0xFFu) << 24);
    in->nalLengthSize = nal_len;
    in->codecType = codec;
    in->ringSurfaceId = ring_id;
}

/* 建好会话 + sel7 + sel0，返回 sel0 的返回码；out 非空时把 sel0 的出参带出来。 */
INT32 BootAndCreateOut(UINT32 ring_surface_size, UINT32 w, UINT32 h, UINT8 codec,
                       UINT32 nal_len, UINT32 init_bytes, UINT32 hi8,
                       UINT8 *scratch, UINT32 cap, abi::CreateDecodeDeviceOut *out)
{
    InitFakes(ring_surface_size);
    const INT32 irc = BootSession(scratch, cap);
    if (irc != kD5500Ok) {
        return irc;
    }
    abi::SetCallbackIn cb;
    abi::SetCallbackOut cbo;
    Zero(cb);
    Zero(cbo);
    cb.callback = 0x1234u;
    cb.refCon = 0x5678u;
    const INT32 crc = g_sess.HandleSetCallback(&cb, sizeof(cb), &cbo, sizeof(cbo));
    if (crc != kD5500Ok) {
        return crc;
    }
    abi::CreateDecodeDeviceIn in;
    abi::CreateDecodeDeviceOut local;
    Zero(local);
    FillCreate(&in, w, h, codec, nal_len, init_bytes, kSurfRingId, hi8);
    const INT32 rc = g_sess.HandleCreateDecodeDevice(&in, sizeof(in), &local, sizeof(local),
                                                     nullptr);
    if (out != nullptr) {
        *out = local;
    }
    return rc;
}

/* 建好会话 + sel7 + sel0，返回 sel0 的返回码。 */
INT32 BootAndCreate(UINT32 ring_surface_size, UINT32 w, UINT32 h, UINT8 codec,
                    UINT32 nal_len, UINT32 init_bytes, UINT32 hi8,
                    UINT8 *scratch, UINT32 cap)
{
    return BootAndCreateOut(ring_surface_size, w, h, codec, nal_len, init_bytes, hi8,
                            scratch, cap, nullptr);
}

/* 按**字节偏移**读 CreateDecodeDeviceOut 里的小端 u32（不走 union/指针转换）。
 * v144 的用例用 +0x30 / +0x3C / +0x40 直接断言 SPS 填出来的字段。 */
UINT32 OutU32(const abi::CreateDecodeDeviceOut *out, UINT32 off)
{
    const UINT8 *b = reinterpret_cast<const UINT8 *>(out) + off;
    return static_cast<UINT32>(b[0]) | (static_cast<UINT32>(b[1]) << 8) |
           (static_cast<UINT32>(b[2]) << 16) | (static_cast<UINT32>(b[3]) << 24);
}

/* 把某个 fake surface 改成指定像素格式的目标面：is_pixel 语义与 ConfigureSurf 一致，
 * 但 pixel_format/plane_count 由调用方定（'L008' pl=0、'x420' pl=2 等）。 */
void ConfigurePixelSurf(int slot, UINT32 id, UINT8 *va, UINT32 size, UINT32 pixel_format,
                        UINT32 plane_count, UINT32 w, UINT32 h)
{
    FakeSurf &s = g_fs.surf[slot];
    s.id = id;
    s.va = va;
    s.size = size;
    s.width = w;
    s.height = h;
    s.pixel_format = pixel_format;
    s.plane_count = plane_count;
    s.live = 0;
    s.planes[0].width = w;
    s.planes[0].height = h;
    s.planes[0].bytes_per_row = w;
    s.planes[0].offset = 0u;
    s.planes[0].alloc_size = w * h;
    s.planes[1].width = w;
    s.planes[1].height = h / 2u;
    s.planes[1].bytes_per_row = w;
    s.planes[1].offset = w * h;
    s.planes[1].alloc_size = w * (h / 2u);
}

/* 一帧的公共填法（与 TestDecodeEndToEnd 的帧提交保持一致）。 */
INT32 SubmitFrame(const UINT8 *nal, UINT32 nal_len, UINT32 frame_index, UINT32 ring_offset,
                  abi::DecodeFrameOut *dout)
{
    const UINT32 flen = AppendAvccNal(g_ring, ring_offset, nal, nal_len) - ring_offset;
    abi::DecodeFrameIn din;
    Zero(din);
    Zero(*dout);
    din.bitstreamSize = flen;
    din.frameIndex = frame_index;
    din.pixelBufferId = 0u;
    din.pixelBufferId2 = 0xFFFFFFFFu;
    din.ringOffset = ring_offset;
    din.ringSize = g_sess.ring_size();
    din.fps = 30u;
    return g_sess.HandleDecodeFrame(&din, sizeof(din), dout, sizeof(*dout));
}

/* ------------------------------------------------------------------ *
 * A. ABI + computeRingSize
 * ------------------------------------------------------------------ */
void TestAbiAndRingSize()
{
    Check("abi table matches structs", D5500CoreAbiIsConsistent());
    /* 零静态构造器的根：会话必须是平凡默认构造/平凡析构的 POD 类。 */
    static_assert(std::is_trivially_default_constructible<AppleD5500Session>::value,
                  "AppleD5500Session must be trivially default constructible");
    static_assert(std::is_trivially_destructible<AppleD5500Session>::value,
                  "AppleD5500Session must be trivially destructible");
    static_assert(std::is_trivially_default_constructible<D5500BackendOps>::value,
                  "D5500BackendOps must be trivially default constructible");
    CheckU32("dispatch sel2 in", abi::kDispatchTable[2].structInputSize, 0x858u);
    CheckU32("dispatch sel2 out", abi::kDispatchTable[2].structOutputSize, 0x410u);
    CheckU32("dispatch sel7 out", abi::kDispatchTable[7].structOutputSize, 4u);
    CheckU32("record stride", abi::kRingRecordStride, 0x410u);
    /* v151：21H461 0x20187fc48 对 args[2] 无掩码 ⇒ 64 KiB 尾部用满 63 槽
     * （63*0x410 = 0xFFF0 <= 0x10000；64 槽 0x10100 越界）。 */
    CheckU32("record slots", abi::kRingRecordCount, 63u);
    CheckU32("record ring bytes", abi::kRingRecordCount * abi::kRingRecordStride, 0xFFF0u);

    /* v140：分支条件是 spec §1.2 的 `codec & ~1 == 2`，即 avc1(2) 与 hvc1(3)
     * 共用大公式；legacy 'h264'(0) / 'mp4v'(1) 才是 3*W*H。
     * v141：公式后面是 **1 MiB 下限**，不是上限 —— 下面三个实测值（128x128 /
     * 720x1280 / 1080x1920）就是 v140 live 日志里的 ring_surf - 0x10000。 */
    CheckU32("ring legacy h264 320x240",
             AppleD5500Session::ComputeRingSize(0u, 320u, 240u), 230400u);
    CheckU32("ring mpeg4 1280x720",
             AppleD5500Session::ComputeRingSize(1u, 1280u, 720u), 3u * 1280u * 720u);
    /* 4*128*128 = 65536 < 1 MiB ⇒ 下限抬到 0x100000（live 128x128 实测 1 MiB）。 */
    CheckU32("ring avc1 128x128 floored",
             AppleD5500Session::ComputeRingSize(2u, 128u, 128u), 0x100000u);
    CheckU32("ring avc1 320x240 floored",
             AppleD5500Session::ComputeRingSize(2u, 320u, 240u), 0x100000u);
    CheckU32("ring hvc1 640x360 floored",
             AppleD5500Session::ComputeRingSize(3u, 640u, 360u), 0x100000u);
    /* v140 live：720x1280 ring_surf=0x394000 ⇒ ringSize=0x384000=3,686,400。 */
    CheckU32("ring avc1 720x1280 live",
             AppleD5500Session::ComputeRingSize(2u, 720u, 1280u), 3686400u);
    /* v140 live：1080x1920 ring_surf=0x405000 ⇒ ringSize=0x3F4800=4,147,200。 */
    CheckU32("ring avc1 1080x1920 live",
             AppleD5500Session::ComputeRingSize(2u, 1080u, 1920u), 4147200u);
    CheckU32("ring hvc1 1920x1080 live",
             AppleD5500Session::ComputeRingSize(3u, 1920u, 1080u), 4147200u);
    /* 1920x1088 = 2088960 > 0x1FA400 ⇒ 2*WH & ~3 = 4,177,920（0x3FC000）。 */
    CheckU32("ring avc1 1920x1088",
             AppleD5500Session::ComputeRingSize(2u, 1920u, 1088u), 0x3FC000u);
    /* 溢出保险：16384x16384 ⇒ 2*WH=0x20000000 被上限收到 0x10000000。 */
    CheckU32("ring avc1 sanity cap",
             AppleD5500Session::ComputeRingSize(2u, 16384u, 16384u), 0x10000000u);
    CheckU32("ring zero width", AppleD5500Session::ComputeRingSize(0u, 0u, 240u), 0u);
}

/* ------------------------------------------------------------------ *
 * B. 状态机 + 全部 ABI 错误码
 * ------------------------------------------------------------------ */
void TestStateMachine()
{
    InitFakes(0x110000u);
    g_ops = MakeSurfaceOps();
    CheckI32("bridge init", g_bridge.Init(&g_ops), kSurfaceOk);

    D5500BackendOps b = MakeBackend();
    b.notify_async = nullptr;
    CheckI32("init rejects missing notify", g_sess.Init(&g_bridge, b, nullptr, 0u),
             kD5500ErrInvalidArg);
    b = MakeBackend();
    b.free_scratch = nullptr;
    CheckI32("init rejects half scratch", g_sess.Init(&g_bridge, b, nullptr, 0u),
             kD5500ErrInvalidArg);
    b = MakeBackend();
    CheckI32("init rejects null bridge", g_sess.Init(nullptr, b, nullptr, 0u),
             kD5500ErrInvalidArg);
    CheckI32("init ok", g_sess.Init(&g_bridge, b, nullptr, 0u), kD5500Ok);
    Check("state open", g_sess.state() == abi::D5500ClientState::kOpen);

    /* sel2 在 kOpen：0xE00002CD + error 0x138 */
    abi::DecodeFrameIn din;
    abi::DecodeFrameOut dout;
    Zero(din);
    Zero(dout);
    CheckIor("decode before create",
             g_sess.HandleDecodeFrame(&din, sizeof(din), &dout, sizeof(dout)), 0xE00002CDu);
    CheckU32("decode before create error", dout.error, 0x138u);

    /* sel7 参数校验 */
    abi::SetCallbackIn cb;
    abi::SetCallbackOut cbo;
    Zero(cb);
    Zero(cbo);
    cb.callback = 0x1000u;
    cb.refCon = 0x2000u;
    CheckIor("setcb null out", g_sess.HandleSetCallback(&cb, sizeof(cb), nullptr, 4u),
             0xE00002BCu);
    CheckIor("setcb small out", g_sess.HandleSetCallback(&cb, sizeof(cb), &cbo, 3u),
             0xE00002BCu);
    CheckIor("setcb null in", g_sess.HandleSetCallback(nullptr, 0u, &cbo, sizeof(cbo)),
             0xE00002C2u);
    abi::SetCallbackIn cb_bad;
    Zero(cb_bad);
    CheckIor("setcb zero callback", g_sess.HandleSetCallback(&cb_bad, sizeof(cb_bad), &cbo,
                                                            sizeof(cbo)), 0xE00002C2u);

    /* sel0 在 kOpen：0xE00002CD，且不能碰 IOSurface */
    abi::CreateDecodeDeviceIn cin;
    abi::CreateDecodeDeviceOut cout;
    Zero(cin);
    Zero(cout);
    const SpxSpec spec320 = Spec(320u, 240u);
    UINT32 sps320 = 0u;
    const UINT32 avcc_len = BuildAvcC(g_ring, spec320, &sps320);
    FillCreate(&cin, 320u, 240u, 2u, 4u, avcc_len, kSurfRingId, 4u);
    CheckIor("create before setcb",
             g_sess.HandleCreateDecodeDevice(&cin, sizeof(cin), &cout, sizeof(cout), nullptr),
             0xE00002CDu);
    CheckU32("create before setcb: no lookup", static_cast<UINT32>(g_fs.lookups), 0u);

    /* sel7 成功 → 1 */
    CheckI32("setcb ok", g_sess.HandleSetCallback(&cb, sizeof(cb), &cbo, sizeof(cbo)),
             kD5500Ok);
    Check("state callback set", g_sess.state() == abi::D5500ClientState::kCallbackSet);
    Check("setcb stored callback", g_sess.callback() == 0x1000u);
    Check("setcb stored refcon", g_sess.callback_refcon() == 0x2000u);
    CheckU32("setcb out zero", cbo.status, 0u);
    CheckIor("setcb twice", g_sess.HandleSetCallback(&cb, sizeof(cb), &cbo, sizeof(cbo)),
             0xE00002CDu);

    /* sel0 参数校验 */
    CheckIor("create null out",
             g_sess.HandleCreateDecodeDevice(&cin, sizeof(cin), nullptr, 0x48u, nullptr),
             0xE00002C2u);
    CheckIor("create null in",
             g_sess.HandleCreateDecodeDevice(nullptr, 0u, &cout, sizeof(cout), nullptr),
             0xE00002C2u);
    abi::CreateDecodeDeviceIn bad = cin;
    bad.ringSurfaceId = 0u;
    CheckIor("create ring id 0",
             g_sess.HandleCreateDecodeDevice(&bad, sizeof(bad), &cout, sizeof(cout), nullptr),
             0xE00002C2u);
    bad = cin;
    bad.codecType = 5u;
    CheckIor("create bad codec",
             g_sess.HandleCreateDecodeDevice(&bad, sizeof(bad), &cout, sizeof(cout), nullptr),
             0x136u);
    /* v140：AVC 的 'h264'(0) 与 MPEG-4 的 'mp4v'(1) 都被 kext 的 default 分支拒绝。 */
    bad = cin;
    bad.codecType = 0u;
    CheckIor("create legacy h264 rejected",
             g_sess.HandleCreateDecodeDevice(&bad, sizeof(bad), &cout, sizeof(cout), nullptr),
             0x136u);
    bad = cin;
    bad.codecType = 1u;
    CheckIor("create mpeg4 rejected",
             g_sess.HandleCreateDecodeDevice(&bad, sizeof(bad), &cout, sizeof(cout), nullptr),
             0x136u);
    bad = cin;
    bad.nalLengthSize = 3u;
    bad.streamInitBytesAndNalLen &= 0x00FFFFFFu;   /* 高 8 位 0，不回退成 4 */
    CheckIor("create nal len 3",
             g_sess.HandleCreateDecodeDevice(&bad, sizeof(bad), &cout, sizeof(cout), nullptr),
             0xE00002C2u);
    bad = cin;
    bad.width = 0u;
    CheckIor("create width 0",
             g_sess.HandleCreateDecodeDevice(&bad, sizeof(bad), &cout, sizeof(cout), nullptr),
             0xE00002C2u);
    Check("create failures did not map", g_fs.live_surface == 0);

    /* sel0 成功 */
    CheckI32("create ok",
             g_sess.HandleCreateDecodeDevice(&cin, sizeof(cin), &cout, sizeof(cout), nullptr),
             kD5500Ok);
    Check("state device created", g_sess.state() == abi::D5500ClientState::kDeviceCreated);
    CheckU32("create session id", cout.sessionId, 0x1234u);
    CheckU32("create dpb hint", cout.field_000, 10u);
    /* v141：320x240 的 4*WH=307200 < 1 MiB，被下限抬到 0x100000。 */
    CheckU32("create ring size", g_sess.ring_size(), 0x100000u);
    /* 参数集缓存 = [4B start code][SPS][4B start code][PPS]，SPS 是真实生成的那一份。 */
    CheckU32("create param sets len", g_sess.param_sets_len(), 4u + sps320 + 4u + 4u);
    Check("create nal len 4", g_sess.nal_length_size() == 4u);
    Check("create not hevc", !g_sess.is_hevc());
    CheckU32("create open calls", static_cast<UINT32>(g_fb.open_calls), 1u);
    CheckU32("create open codec", g_fb.open_codec, 2u);
    CheckU32("create open width", g_fb.open_width, 320u);
    CheckU32("create open height", g_fb.open_height, 240u);
    CheckU32("create ring map live", static_cast<UINT32>(g_fs.live_surface), 1u);
    CheckIor("create twice",
             g_sess.HandleCreateDecodeDevice(&cin, sizeof(cin), &cout, sizeof(cout), nullptr),
             0xE00002CDu);

    /* sel6 */
    abi::GetSessionIdIn gin;
    abi::GetSessionIdOut gout;
    Zero(gin);
    Zero(gout);
    CheckIor("getsid null out", g_sess.HandleGetSessionId(&gin, sizeof(gin), nullptr, 4u),
             0xE00002C2u);
    CheckI32("getsid ok", g_sess.HandleGetSessionId(&gin, sizeof(gin), &gout, sizeof(gout)),
             kD5500Ok);
    CheckU32("getsid value", gout.sessionId, 0x1234u);

    /* sel5 / flush */
    abi::SetCryptSessionIn scin;
    abi::SetCryptSessionOut scout;
    Zero(scin);
    Zero(scout);
    CheckIor("setcrypt null out",
             g_sess.HandleSetCryptSession(&scin, sizeof(scin), nullptr, 4u), 0xE00002C2u);
    CheckIor("setcrypt null in",
             g_sess.HandleSetCryptSession(nullptr, 0u, &scout, sizeof(scout)), 0xE00002C2u);
    CheckI32("setcrypt ok",
             g_sess.HandleSetCryptSession(&scin, sizeof(scin), &scout, sizeof(scout)), kD5500Ok);
    CheckU32("setcrypt status", scout.status, 0u);
    CheckU32("setcrypt does not flush", static_cast<UINT32>(g_fb.flush_calls), 0u);
    CheckI32("flush ok", g_sess.HandleFlush(&scin, sizeof(scin), &scout, sizeof(scout)),
             kD5500Ok);
    CheckU32("flush called", static_cast<UINT32>(g_fb.flush_calls), 1u);

    /* sel3 */
    abi::MapPixelBufferIn min;
    abi::MapPixelBufferOut mout;
    Zero(min);
    Zero(mout);
    CheckIor("map null out", g_sess.HandleMapPixelBuffer(&min, sizeof(min), nullptr, 4u, nullptr),
             0xE00002C2u);
    min.slot = 0x81u;
    min.ioSurfaceId = kSurfPixAId;
    CheckIor("map bad slot",
             g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout), nullptr),
             0x134u);
    CheckU32("map bad slot status", mout.status, 0x134u);
    min.slot = 0u;
    min.ioSurfaceId = 99u;
    CheckI32("map unknown surface",
             g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout), nullptr),
             kSurfaceErrLookup);
    Check("map unknown surface not valid", !g_sess.pool_slot_mapped(0u));
    min.ioSurfaceId = kSurfPixAId;
    CheckI32("map ok",
             g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout), nullptr),
             kD5500Ok);
    Check("map ok valid", g_sess.pool_slot_mapped(0u));
    CheckU32("map active count", g_sess.active_pool_count(), 1u);

    /* v142：sel3 telemetry 通过 pool_slot() 读回的必须是**真实** surface 几何
     * （iPadOS 的 pixel_format / plane alloc 是发现压缩格式与越界 alloc 的唯一线索）。 */
    const MappedSurface *slot0 = g_sess.pool_slot(0u);
    Check("pool_slot(0) 非空", slot0 != nullptr);
    if (slot0 != nullptr) {
        CheckU32("pool_slot(0) size", slot0->size, kPixelBufSize);
        CheckU32("pool_slot(0) fmt", slot0->pixel_format, kSurfaceNv12PixelFormat);
        CheckU32("pool_slot(0) plane_count", slot0->plane_count, 2u);
        CheckU32("pool_slot(0) p0 w", slot0->planes[0].width, kFrameWidth);
        CheckU32("pool_slot(0) p0 h", slot0->planes[0].height, kFrameHeight);
        CheckU32("pool_slot(0) p0 bpr", slot0->planes[0].bytes_per_row, kFrameWidth);
        CheckU32("pool_slot(0) p0 off", slot0->planes[0].offset, 0u);
        CheckU32("pool_slot(0) p0 alloc", slot0->planes[0].alloc_size,
                 kFrameWidth * kFrameHeight);
        CheckU32("pool_slot(0) p1 off", slot0->planes[1].offset, kFrameWidth * kFrameHeight);
        CheckU32("pool_slot(0) p1 alloc", slot0->planes[1].alloc_size,
                 kFrameWidth * (kFrameHeight / 2u));
    }
    Check("pool_slot(未映射槽) 为空", g_sess.pool_slot(1u) == nullptr);
    Check("pool_slot(越界槽) 为空", g_sess.pool_slot(0x81u) == nullptr);
    Check("pool_slot(超大槽) 为空", g_sess.pool_slot(0xFFFFFFFFu) == nullptr);
    CheckU32("map live surfaces", static_cast<UINT32>(g_fs.live_surface), 2u);

    /* v149：同槽重复注册**同一个** surface_id 必须复用既有内核映射。
     * v148b 真机 4K60 前 2 秒 copy=38~40ms 的根因就是旧逻辑每帧 Unmap+MapById，
     * 把刚预热好的 12.4MB IOSurface 内核映射拆掉，下一帧首次写入又整段缺页。
     * 精确断言：map_calls / unmap_calls 都不增加，映射仍有效且仍可写。 */
    const int map_before_reuse = g_fs.map_calls;
    const int unmap_before_reuse = g_fs.unmap_calls;
    const int live_map_before_reuse = g_fs.live_map;
    const int geom_before_reuse = g_fs.geom_calls;
    CheckI32("re-register same surface ok",
             g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout), nullptr),
             kD5500Ok);
    CheckU32("re-register same surface status", mout.status, 0u);
    CheckU32("re-register same surface map_calls +0",
             static_cast<UINT32>(g_fs.map_calls - map_before_reuse), 0u);
    CheckU32("re-register same surface unmap_calls +0",
             static_cast<UINT32>(g_fs.unmap_calls - unmap_before_reuse), 0u);
    CheckU32("re-register same surface live_map +0",
             static_cast<UINT32>(g_fs.live_map - live_map_before_reuse), 0u);
    Check("re-register same surface still valid", g_sess.pool_slot_mapped(0u));
    CheckU32("re-register same surface id", g_sess.pool_slot(0u)->surface_id, kSurfPixAId);
    Check("re-register same surface keeps va",
          g_sess.pool_slot(0u)->va == g_pix_a);
    CheckU32("re-register same surface active count", g_sess.active_pool_count(), 1u);
    CheckU32("re-register same surface geom not requeried",
             static_cast<UINT32>(g_fs.geom_calls), geom_before_reuse);
    /* 复用后的映射必须仍然可用：直接写一格再读回（host 侧 va 就是 g_pix_a）。 */
    g_sess.pool_slot(0u)->va[0] = 0x5Au;
    CheckU32("re-register same surface writable", static_cast<UINT32>(g_pix_a[0]), 0x5Au);

    /* 同槽换**另一个** surface_id：必须 Unmap 旧的、Map 新的各一次。 */
    const int unmap_before = g_fs.unmap_calls;
    const int map_before_switch = g_fs.map_calls;
    min.ioSurfaceId = kSurfPixBId;
    CheckI32("remap slot ok",
             g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout), nullptr),
             kD5500Ok);
    CheckU32("remap released old", static_cast<UINT32>(g_fs.unmap_calls - unmap_before), 1u);
    CheckU32("remap mapped new", static_cast<UINT32>(g_fs.map_calls - map_before_switch), 1u);
    Check("remap new mapping valid", g_sess.pool_slot_mapped(0u));
    CheckU32("remap new mapping id", g_sess.pool_slot(0u)->surface_id, kSurfPixBId);
    Check("remap new mapping va", g_sess.pool_slot(0u)->va == g_pix_b);
    CheckU32("remap geom requeried",
             static_cast<UINT32>(g_fs.geom_calls - geom_before_reuse), 1u);
    CheckU32("remap active count", g_sess.active_pool_count(), 1u);
    CheckU32("remap live surfaces", static_cast<UINT32>(g_fs.live_surface), 2u);
    CheckU32("remap live maps", static_cast<UINT32>(g_fs.live_map), 2u);

    /* sel4 */
    abi::UnmapPixelBufferIn uin;
    abi::UnmapPixelBufferOut uout;
    Zero(uin);
    Zero(uout);
    uin.slot = 0x81u;
    CheckIor("unmap bad slot", g_sess.HandleUnmapPixelBuffer(&uin, sizeof(uin), &uout,
                                                            sizeof(uout)), 0x134u);
    CheckU32("unmap bad slot status", uout.status, 0x134u);
    uin.slot = 5u;   /* 未映射槽：幂等成功 */
    CheckI32("unmap free slot", g_sess.HandleUnmapPixelBuffer(&uin, sizeof(uin), &uout,
                                                              sizeof(uout)), kD5500Ok);
    CheckU32("unmap free slot status", uout.status, 0u);
    uin.slot = 0u;
    CheckI32("unmap ok", g_sess.HandleUnmapPixelBuffer(&uin, sizeof(uin), &uout, sizeof(uout)),
             kD5500Ok);
    Check("unmap cleared", !g_sess.pool_slot_mapped(0u));
    CheckU32("unmap active count", g_sess.active_pool_count(), 0u);

    /* v149：Unmap 之后同槽重新注册**同一** surface_id 不能复用（已无映射），
     * 必须重新 MapById 一次 —— 否则就是把悬空句柄当有效映射用。 */
    const int map_before_stale = g_fs.map_calls;
    CheckI32("re-map after unmap ok",
             g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout), nullptr),
             kD5500Ok);
    CheckU32("re-map after unmap maps once",
             static_cast<UINT32>(g_fs.map_calls - map_before_stale), 1u);
    Check("re-map after unmap valid", g_sess.pool_slot_mapped(0u));
    CheckU32("re-map after unmap active count", g_sess.active_pool_count(), 1u);
    uin.slot = 0u;
    CheckI32("unmap again ok",
             g_sess.HandleUnmapPixelBuffer(&uin, sizeof(uin), &uout, sizeof(uout)), kD5500Ok);
    Check("unmap again cleared", !g_sess.pool_slot_mapped(0u));
    CheckU32("unmap again active count", g_sess.active_pool_count(), 0u);

    /* sel1 */
    abi::DestroyDecodeDeviceIn xin;
    abi::DestroyDecodeDeviceOut xout;
    Zero(xin);
    Zero(xout);
    CheckIor("destroy null out",
             g_sess.HandleDestroyDecodeDevice(&xin, sizeof(xin), nullptr, 0x84u), 0xE00002C2u);
    CheckI32("destroy ok",
             g_sess.HandleDestroyDecodeDevice(&xin, sizeof(xin), &xout, sizeof(xout)), kD5500Ok);
    Check("state destroyed", g_sess.state() == abi::D5500ClientState::kDestroyed);
    CheckU32("destroy primary count", xout.primaryBufferCount, 0u);
    CheckU32("destroy secondary count", xout.secondaryBufferCount, 0u);
    CheckU32("destroy close calls", static_cast<UINT32>(g_fb.close_calls), 1u);
    CheckU32("destroy surfaces released", static_cast<UINT32>(g_fs.live_surface), 0u);
    CheckIor("destroy twice",
             g_sess.HandleDestroyDecodeDevice(&xin, sizeof(xin), &xout, sizeof(xout)),
             0xE00002CDu);

    /* Teardown 幂等 */
    g_sess.Teardown();
    g_sess.Teardown();
    CheckU32("teardown close once", static_cast<UINT32>(g_fb.close_calls), 1u);
    CheckU32("teardown no surfaces", static_cast<UINT32>(g_fs.live_surface), 0u);
    CheckU32("teardown no locks", static_cast<UINT32>(g_fs.lock_depth), 0u);
    CheckI32("re-init after teardown", BootSession(nullptr, 0u), kD5500Ok);
    Check("re-init state open", g_sess.state() == abi::D5500ClientState::kOpen);
    CheckU32("re-init counters", g_sess.frames_decoded(), 0u);
    g_sess.Teardown();
}

/* ------------------------------------------------------------------ *
 * C. 端到端解码（AVCC→Annex-B + 512 stride NV12 → tight IOSurface）
 * ------------------------------------------------------------------ */
void TestDecodeEndToEnd()
{
    static const UINT8 idr[] = { 0x65, 0x88, 0x84, 0x00, 0x10, 0x20, 0x30, 0x40 };
    static const UINT8 non_idr[] = { 0x41, 0x9A, 0x00, 0x11, 0x22 };

    const UINT32 avcc_len = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);
    const INT32 crc = BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc_len, 4u, nullptr, 0u);
    CheckI32("e2e create", crc, kD5500Ok);
    CheckU32("e2e ring size", g_sess.ring_size(), 0x100000u);

    abi::MapPixelBufferIn min;
    abi::MapPixelBufferOut mout;
    Zero(min);
    Zero(mout);
    min.slot = 0u;
    min.ioSurfaceId = kSurfPixAId;
    CheckI32("e2e map slot", g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout),
                                                         nullptr), kD5500Ok);

    /* 帧 0：IDR（首帧强制前置参数集） */
    UINT32 off = 0x100u;
    UINT32 flen = AppendAvccNal(g_ring, off, idr, static_cast<UINT32>(sizeof(idr))) - off;

    abi::DecodeFrameIn din;
    abi::DecodeFrameOut dout;
    Zero(din);
    Zero(dout);
    const int unlock_before = g_fs.unlock_calls;
    din.bitstreamSize = flen;
    din.frameIndex = 0u;
    din.pixelBufferId = 0u;
    din.pixelBufferId2 = 0xFFFFFFFFu;
    din.ringOffset = off;
    din.ringSize = g_sess.ring_size();
    din.fps = 30u;
    din.drmFlags = 0u;
    din.enableIOFenceMode = 0u;
    CheckI32("e2e decode frame0",
             g_sess.HandleDecodeFrame(&din, sizeof(din), &dout, sizeof(dout)), kD5500Ok);
    CheckU32("f0 error", dout.error, 0u);
    CheckU32("f0 frameIndexEcho", dout.frameIndexEcho, 0u);
    CheckU32("f0 pixelBufferCount", dout.pixelBufferCount, 1u);
    CheckU32("f0 secondaryBufferCount", dout.secondaryBufferCount, 0u);
    CheckU32("f0 displayBufferId", dout.displayBufferId, 0u);
    CheckU32("f0 pixelBufferId2Echo", dout.pixelBufferId2Echo, 0xFFFFFFFFu);
    CheckU32("f0 ringOffset", dout.ringOffset, off);
    CheckU32("f0 ringBytes", static_cast<UINT32>(dout.ringBytes), flen);
    const UINT16 *primary = reinterpret_cast<const UINT16 *>(dout.reserved_008);
    CheckU32("f0 primary slot array", primary[0], 0u);
    CheckU32("f0 frame counter", g_sess.frames_decoded(), 1u);
    CheckU32("f0 decode errors", g_sess.decode_errors(), 0u);
    Check("f0 annexb starts with start code", g_fb.prefix_ok == 1);
    CheckU32("f0 start codes (sps+pps+idr)", static_cast<UINT32>(g_fb.start_codes), 3u);
    CheckU32("f0 release_frame", static_cast<UINT32>(g_fb.release_calls), 1u);
    CheckU32("f0 notify count", static_cast<UINT32>(g_fb.notify_calls), 1u);
    CheckU32("f0 notify frame", static_cast<UINT32>(g_fb.n_frame), 0u);
    CheckU32("f0 notify status", static_cast<UINT32>(g_fb.n_status), 0u);
    CheckU32("f0 notify slot", static_cast<UINT32>(g_fb.n_slot), 0u);
    Check("f0 two MarkDirty pairs", g_fs.unlock_calls == unlock_before + 2);
    CheckU32("f0 cache_clean calls", static_cast<UINT32>(g_fb.cache_clean_calls), 3u);

    /* 像素级比对：512 stride → tight 64B 行 */
    bool y_ok = true;
    bool uv_ok = true;
    for (UINT32 r = 0; r < kFrameHeight; ++r) {
        for (UINT32 c = 0; c < kFrameWidth; ++c) {
            if (g_pix_a[r * kFrameWidth + c] != g_nv12[r * 512u + c]) {
                y_ok = false;
            }
        }
    }
    const UINT32 uv_off = kFrameWidth * kFrameHeight;
    const UINT32 uv_base = 512u * 512u;
    for (UINT32 r = 0; r < kFrameHeight / 2u; ++r) {
        for (UINT32 c = 0; c < kFrameWidth; ++c) {
            if (g_pix_a[uv_off + r * kFrameWidth + c] != g_nv12[uv_base + r * 512u + c]) {
                uv_ok = false;
            }
        }
    }
    Check("f0 nv12 Y pixel-exact", y_ok);
    Check("f0 nv12 UV pixel-exact", uv_ok);

    /* 0x410 记录镜像：ringBase + ringSize + 0x410*0 */
    const UINT32 rec0 = g_sess.RingRecordOffset(0u);
    CheckU32("record offset f0", rec0, g_sess.ring_size());
    Check("f0 record mirror",
          std::memcmp(&dout, g_ring + rec0, sizeof(dout)) == 0);
    CheckU32("record writes", g_sess.record_writes(), 1u);
    /* 相邻记录槽未被写 */
    Check("f0 record slot1 untouched", g_ring[rec0 + 0x410u] == 0u);

    /* 帧 1：非 IDR（不前置参数集） */
    off = 0x200u;
    flen = AppendAvccNal(g_ring, off, non_idr, static_cast<UINT32>(sizeof(non_idr))) - off;
    Zero(din);
    Zero(dout);
    din.bitstreamSize = flen;
    din.frameIndex = 1u;
    din.pixelBufferId = 0u;
    din.pixelBufferId2 = 0xFFFFFFFFu;
    din.ringOffset = off;
    din.ringSize = g_sess.ring_size();
    din.fps = 30u;
    CheckI32("e2e decode frame1",
             g_sess.HandleDecodeFrame(&din, sizeof(din), &dout, sizeof(dout)), kD5500Ok);
    CheckU32("f1 error", dout.error, 0u);
    CheckU32("f1 start codes (non-idr only)", static_cast<UINT32>(g_fb.start_codes), 1u);
    CheckU32("f1 frame counter", g_sess.frames_decoded(), 2u);
    const UINT32 rec1 = g_sess.RingRecordOffset(1u);
    CheckU32("record offset f1", rec1, g_sess.ring_size() + 0x410u);
    Check("f1 record mirror", std::memcmp(&dout, g_ring + rec1, sizeof(dout)) == 0);
    CheckU32("f1 notify frame", static_cast<UINT32>(g_fb.n_frame), 1u);
    CheckU32("f1 notify rec slot (frame&0xF, not pixelBufferId)", static_cast<UINT32>(g_fb.n_slot), 1u);

    /* 帧 16：63 不是 2 的幂 ⇒ 记录槽 16，**不再**复用记录槽 0。
     * （旧 16 槽实现里 frame16 会覆写 frame0，正是 v150 4K30 真倒退的机制。） */
    off = 0x300u;
    flen = AppendAvccNal(g_ring, off, idr, static_cast<UINT32>(sizeof(idr))) - off;
    Zero(din);
    Zero(dout);
    din.bitstreamSize = flen;
    din.frameIndex = 16u;
    din.pixelBufferId = 0u;
    din.pixelBufferId2 = 0u;
    din.ringOffset = off;
    din.ringSize = g_sess.ring_size();
    CheckI32("e2e decode frame16",
             g_sess.HandleDecodeFrame(&din, sizeof(din), &dout, sizeof(dout)), kD5500Ok);
    CheckU32("f16 frameIndexEcho", dout.frameIndexEcho, 16u);
    CheckU32("f16 record slot is 16", g_sess.RingRecordOffset(16u),
             g_sess.ring_size() + 0x410u * 16u);
    CheckU32("f16 record echo in ring",
             *reinterpret_cast<const UINT32 *>(g_ring + g_sess.ring_size() + 0x410u * 16u + 0x90u),
             16u);
    CheckU32("f16 notify rec slot stays 16", static_cast<UINT32>(g_fb.n_slot), 16u);

    /* 帧 63：0..62 各占一槽，第 63 帧才回绕到记录槽 0。 */
    off = 0x380u;
    flen = AppendAvccNal(g_ring, off, idr, static_cast<UINT32>(sizeof(idr))) - off;
    Zero(din);
    Zero(dout);
    din.bitstreamSize = flen;
    din.frameIndex = 63u;
    din.pixelBufferId = 0u;
    din.pixelBufferId2 = 0u;
    din.ringOffset = off;
    din.ringSize = g_sess.ring_size();
    CheckI32("e2e decode frame63",
             g_sess.HandleDecodeFrame(&din, sizeof(din), &dout, sizeof(dout)), kD5500Ok);
    CheckU32("f63 frameIndexEcho", dout.frameIndexEcho, 63u);
    CheckU32("f63 record slot wraps to 0", g_sess.RingRecordOffset(63u), g_sess.ring_size());
    CheckU32("f63 record echo in ring",
             *reinterpret_cast<const UINT32 *>(g_ring + rec0 + 0x90u), 63u);
    CheckU32("f63 notify rec slot wraps to 0", static_cast<UINT32>(g_fb.n_slot), 0u);
    CheckU32("framecounter", g_sess.frames_decoded(), 4u);
    CheckU32("scratch allocated once", static_cast<UINT32>(g_fb.alloc_calls), 1u);

    /* v145 回归：pixelBufferId=19 与 frameIndex=17 (rec_slot=1) 不相等时，
     * notify_async 必须传 rec_slot=17（不是 19），且 ring[ringSize + 0x410*rec_slot]
     * 存有 displayBufferId=19。v151：63 槽下 17 % 63 = 17（旧 16 槽才是 1）。 */
    abi::MapPixelBufferIn min19;
    abi::MapPixelBufferOut mout19;
    Zero(min19);
    Zero(mout19);
    min19.slot = 19u;
    min19.ioSurfaceId = kSurfPixBId;
    CheckI32("e2e map slot19",
             g_sess.HandleMapPixelBuffer(&min19, sizeof(min19), &mout19, sizeof(mout19), nullptr),
             kD5500Ok);
    off = 0x400u;
    flen = AppendAvccNal(g_ring, off, non_idr, static_cast<UINT32>(sizeof(non_idr))) - off;
    Zero(din);
    Zero(dout);
    din.bitstreamSize = flen;
    din.frameIndex = 17u;
    din.pixelBufferId = 19u;
    din.pixelBufferId2 = 0xFFFFFFFFu;
    din.ringOffset = off;
    din.ringSize = g_sess.ring_size();
    CheckI32("e2e decode frame17 slot19",
             g_sess.HandleDecodeFrame(&din, sizeof(din), &dout, sizeof(dout)), kD5500Ok);
    CheckU32("f17 notify frame", static_cast<UINT32>(g_fb.n_frame), 17u);
    CheckU32("f17 notify rec slot == 17%63 (not pixelBufferId 19)", static_cast<UINT32>(g_fb.n_slot), 17u);
    const UINT32 rec17 = g_sess.ring_size() + 0x410u * static_cast<UINT32>(g_fb.n_slot);
    CheckU32("f17 ring record frameIndexEcho", *reinterpret_cast<const UINT32 *>(g_ring + rec17 + 0x90u), 17u);
    CheckU32("f17 ring record displayBufferId", *reinterpret_cast<const UINT32 *>(g_ring + rec17 + 0x94u), 19u);
    CheckU32("f17 ring record error", *reinterpret_cast<const UINT32 *>(g_ring + rec17 + 0x88u), 0u);

    /* ---- 失败路径 ---- */
    const UINT32 frames_before = g_sess.frames_decoded();
    const UINT32 errs_before = g_sess.decode_errors();

    Zero(din);
    Zero(dout);
    din.bitstreamSize = 0u;
    din.frameIndex = 2u;
    din.pixelBufferId = 0u;
    CheckIor("decode zero size", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                          sizeof(dout)), 0xE00002C2u);

    Zero(dout);
    din.bitstreamSize = flen;
    din.drmFlags = 1u;
    CheckIor("decode drm h264", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                         sizeof(dout)), 0x136u);
    CheckU32("decode drm error field", dout.error, 0x136u);

    Zero(dout);
    din.drmFlags = 0u;
    din.enableIOFenceMode = 2u;
    CheckIor("decode fence 2", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                        sizeof(dout)), 0xE00002C2u);

    Zero(dout);
    din.enableIOFenceMode = 0u;
    din.pixelBufferId = 0x81u;
    CheckIor("decode bad slot", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                         sizeof(dout)), 0x134u);
    CheckU32("decode bad slot error", dout.error, 0x134u);

    Zero(dout);
    din.pixelBufferId = 1u;   /* 未映射槽 */
    CheckIor("decode unmapped slot", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                              sizeof(dout)), 0x138u);
    CheckU32("decode unmapped error", dout.error, 0x138u);

    Zero(dout);
    din.pixelBufferId = 0u;
    din.ringOffset = g_sess.ring_size();
    CheckIor("decode ringOffset oob", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                               sizeof(dout)), 0xE00002C2u);

    Zero(dout);
    din.ringOffset = 0x100u;
    /* v141：略微不同的 in->ringSize 会被**采纳**（见 TestRingSizeAdoption），只有
     * "ring surface 放不下 in->ringSize + 16×0x410 记录区" 才继续按 ABI 拒绝。 */
    din.ringSize = g_sess.ring_surface_size();
    CheckIor("decode ringSize out of bounds", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                                      sizeof(dout)), 0xE00002C2u);
    CheckU32("oob ringSize keeps session ring", g_sess.ring_size(), 0x100000u);

    /* 坏长度前缀 → 转换失败，帧级错误写进记录，返回 0 */
    Zero(dout);
    din.ringSize = g_sess.ring_size();
    g_ring[0x400] = 0xFFu;
    g_ring[0x401] = 0xFFu;
    g_ring[0x402] = 0xFFu;
    g_ring[0x403] = 0xFFu;
    din.ringOffset = 0x400u;
    din.bitstreamSize = 8u;
    CheckI32("decode bad bitstream", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                              sizeof(dout)), kD5500Ok);
    CheckU32("decode bad bitstream error", dout.error, 0x139u);
    /* v151：失败帧也必须落 0x410 记录 + 非 0 status 回调，否则客户端
     * lastFrameEmitted 卡死、ring/像素槽都不释放。 */
    CheckU32("decode bad bitstream notify status", static_cast<UINT32>(g_fb.n_status), 0x139u);
    CheckU32("decode bad bitstream notify slot", static_cast<UINT32>(g_fb.n_slot),
             din.frameIndex % 63u);
    const UINT32 bad_rec = g_sess.ring_size() + 0x410u * (din.frameIndex % 63u);
    CheckU32("decode bad bitstream record error",
             *reinterpret_cast<const UINT32 *>(g_ring + bad_rec + 0x88u), 0x139u);
    CheckU32("decode bad bitstream record echo",
             *reinterpret_cast<const UINT32 *>(g_ring + bad_rec + 0x90u), din.frameIndex);
    CheckU32("decode bad bitstream record bytes",
             *reinterpret_cast<const UINT32 *>(g_ring + bad_rec + 0xA0u), din.bitstreamSize);

    /* backend 失败 */
    Zero(dout);
    din.ringOffset = 0x200u;
    din.bitstreamSize = 9u;
    g_fb.fail_decode = 1;
    CheckI32("decode backend fail", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                             sizeof(dout)), kD5500Ok);
    CheckU32("decode backend error", dout.error, 0x13Au);
    CheckU32("decode backend notify status", static_cast<UINT32>(g_fb.n_status), 0x13Au);
    CheckU32("decode backend notify slot", static_cast<UINT32>(g_fb.n_slot), din.frameIndex % 63u);
    CheckU32("decode backend record error",
             *reinterpret_cast<const UINT32 *>(
                 g_ring + g_sess.ring_size() + 0x410u * (din.frameIndex % 63u) + 0x88u),
             0x13Au);
    g_fb.fail_decode = 0;

    /* NV12 拷贝失败：仍然必须 release_frame */
    Zero(dout);
    const int rel_before = g_fb.release_calls;
    g_fb.bad_geometry = 1;
    CheckI32("decode copy fail", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                          sizeof(dout)), kD5500Ok);
    CheckU32("decode copy error", dout.error, 0x13Bu);
    CheckU32("decode copy notify status", static_cast<UINT32>(g_fb.n_status), 0x13Bu);
    CheckU32("decode copy notify slot", static_cast<UINT32>(g_fb.n_slot), din.frameIndex % 63u);
    CheckU32("decode copy record error",
             *reinterpret_cast<const UINT32 *>(
                 g_ring + g_sess.ring_size() + 0x410u * (din.frameIndex % 63u) + 0x88u),
             0x13Bu);
    Check("copy fail still releases", g_fb.release_calls == rel_before + 1);
    g_fb.bad_geometry = 0;

    CheckU32("fails did not advance frames", g_sess.frames_decoded(), frames_before);
    CheckU32("decode errors counted", g_sess.decode_errors(), errs_before + 10u);

    /* Teardown 从 kDeviceCreated：零泄漏 + 暂存区归还 */
    g_sess.Teardown();
    CheckU32("td close", static_cast<UINT32>(g_fb.close_calls), 1u);
    CheckU32("td no surfaces", static_cast<UINT32>(g_fs.live_surface), 0u);
    CheckU32("td no maps", static_cast<UINT32>(g_fs.live_map), 0u);
    CheckU32("td no locks", static_cast<UINT32>(g_fs.lock_depth), 0u);
    CheckU32("td scratch freed", static_cast<UINT32>(g_fb.free_calls), 1u);
    g_sess.Teardown();
    CheckU32("td idempotent close", static_cast<UINT32>(g_fb.close_calls), 1u);
}

/* ------------------------------------------------------------------ *
 * D. ring 折返
 * ------------------------------------------------------------------ */
void TestRingWrap()
{
    static const UINT8 idr[] = { 0x65, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77 };
    const UINT32 avcc_len = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);
    CheckI32("wrap create",
             BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc_len, 4u, nullptr, 0u),
             kD5500Ok);

    abi::MapPixelBufferIn min;
    abi::MapPixelBufferOut mout;
    Zero(min);
    Zero(mout);
    min.slot = 0u;
    min.ioSurfaceId = kSurfPixAId;
    CheckI32("wrap map", g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout),
                                                     nullptr), kD5500Ok);

    /* 构造跨尾部的 AVCC 帧：16 字节 = 4 字节长度 + 12 字节 NAL，尾部只放前 10 字节。 */
    UINT8 tmp[64];
    const UINT32 tmp_len = AppendAvccNal(tmp, 0u, idr, static_cast<UINT32>(sizeof(idr)));
    const UINT32 ring_size = g_sess.ring_size();
    const UINT32 tail = 10u;
    for (UINT32 i = 0; i < tail; ++i) {
        g_ring[ring_size - tail + i] = tmp[i];
    }
    for (UINT32 i = tail; i < tmp_len; ++i) {
        g_ring[i - tail] = tmp[i];
    }

    abi::DecodeFrameIn din;
    abi::DecodeFrameOut dout;
    Zero(din);
    Zero(dout);
    din.bitstreamSize = tmp_len;
    din.frameIndex = 1u;
    din.pixelBufferId = 0u;
    din.pixelBufferId2 = 0xFFFFFFFFu;
    din.ringOffset = ring_size - tail;
    din.ringSize = ring_size;
    CheckI32("wrap decode", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout, sizeof(dout)),
             kD5500Ok);
    CheckU32("wrap error", dout.error, 0u);
    CheckU32("wrap ringBytes", static_cast<UINT32>(dout.ringBytes), tmp_len);
    CheckU32("wrap frames", g_sess.frames_decoded(), 1u);
    Check("wrap annexb prefix", g_fb.prefix_ok == 1);
    CheckU32("wrap start codes", static_cast<UINT32>(g_fb.start_codes), 3u);
    CheckU32("wrap notify frame", static_cast<UINT32>(g_fb.n_frame), 1u);
    g_sess.Teardown();
    CheckU32("wrap td no surfaces", static_cast<UINT32>(g_fs.live_surface), 0u);
}

/* ------------------------------------------------------------------ *
 * E. ring 尺寸回退 / 失败
 * ------------------------------------------------------------------ */
void TestRingSizeFallback()
{
    const UINT32 avcc_len = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);
    /* v141：320x240 公式值被下限抬到 0x100000，0x100000 + 0x10000 > 0x40000
     * ⇒ 回退 ringSize = size - 0x10000 */
    CheckI32("fallback create",
             BootAndCreate(0x40000u, 320u, 240u, 2u, 4u, avcc_len, 4u, nullptr, 0u), kD5500Ok);
    CheckU32("fallback ring size", g_sess.ring_size(), 0x40000u - 0x10000u);
    g_sess.Teardown();

    /* surface 比固定记录区还小 ⇒ 明确失败且不留映射 */
    CheckI32("tiny surface create",
             BootAndCreate(0x8000u, 320u, 240u, 2u, 4u, avcc_len, 4u, nullptr, 0u),
             kD5500ErrNoSpace);
    Check("tiny surface: no mapping left", g_fs.live_surface == 0);
    Check("tiny surface: state stays callbackset",
          g_sess.state() == abi::D5500ClientState::kCallbackSet);
    g_sess.Teardown();
}

/* ------------------------------------------------------------------ *
 * E2. v141：sel2 采纳用户态 in->ringSize（v140 逐帧 -536870206 的修复点）
 * ------------------------------------------------------------------ */
void TestRingSizeAdoption()
{
    static const UINT8 idr[] = { 0x65, 0x88, 0x84, 0x00, 0x10, 0x20, 0x30, 0x40 };
    const UINT32 avcc_len = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);
    /* surface 0x400000：装得下 "用户态 ringSize + 16×0x410 记录区" 的任何合理值。 */
    CheckI32("adopt create",
             BootAndCreate(0x400000u, 320u, 240u, 2u, 4u, avcc_len, 4u, nullptr, 0u),
             kD5500Ok);
    CheckU32("adopt kext formula ring", g_sess.ring_size(), 0x100000u);

    abi::MapPixelBufferIn min;
    abi::MapPixelBufferOut mout;
    abi::DecodeFrameIn din;
    abi::DecodeFrameOut dout;
    Zero(min);
    Zero(mout);
    Zero(din);
    Zero(dout);
    min.slot = 0u;
    min.ioSurfaceId = kSurfPixAId;
    CheckI32("adopt map", g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout),
                                                      nullptr), kD5500Ok);

    /* 用户态容量与 kext 公式值不同（+0x1000）：必须被采纳，而不是拒帧。 */
    const UINT32 off = 0x100u;
    const UINT32 flen = AppendAvccNal(g_ring, off, idr, static_cast<UINT32>(sizeof(idr))) - off;
    const UINT32 adopted = 0x101000u;
    din.bitstreamSize = flen;
    din.frameIndex = 0u;
    din.pixelBufferId = 0u;
    din.ringOffset = off;
    din.ringSize = adopted;
    din.fps = 30u;
    CheckI32("adopt decode", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout, sizeof(dout)),
             kD5500Ok);
    CheckU32("adopt decode error", dout.error, 0u);
    CheckU32("adopt ring size", g_sess.ring_size(), adopted);
    CheckU32("adopt record base follows userspace size", g_sess.RingRecordOffset(0u), adopted);
    Check("adopt record mirror", std::memcmp(&dout, g_ring + adopted, sizeof(dout)) == 0);
    CheckU32("adopt frames", g_sess.frames_decoded(), 1u);
    CheckU32("adopt no decode errors", g_sess.decode_errors(), 0u);

    /* 万一现场又改回来（用户态把 ringSize 调小到 0xFF000）：同样采纳，记录区基址回移。 */
    Zero(dout);
    din.frameIndex = 1u;
    din.ringSize = 0xFF000u;
    CheckI32("adopt shrink decode", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                             sizeof(dout)), kD5500Ok);
    CheckU32("adopt shrink ring size", g_sess.ring_size(), 0xFF000u);
    CheckU32("adopt shrink record base", g_sess.RingRecordOffset(1u), 0xFF000u + 0x410u);
    Check("adopt shrink record mirror",
          std::memcmp(&dout, g_ring + 0xFF000u + 0x410u, sizeof(dout)) == 0);

    /* 越界：surface 里已经没有 16×0x410 记录区的位置 ⇒ 仍然按 ABI 拒绝且不改状态。 */
    const UINT32 errs_before = g_sess.decode_errors();
    const UINT32 ring_before = g_sess.ring_size();
    Zero(dout);
    din.ringSize = g_sess.ring_surface_size();
    CheckIor("adopt rejects out-of-bounds ringSize",
             g_sess.HandleDecodeFrame(&din, sizeof(din), &dout, sizeof(dout)), 0xE00002C2u);
    CheckU32("adopt oob keeps ring size", g_sess.ring_size(), ring_before);
    CheckU32("adopt oob counted", g_sess.decode_errors(), errs_before + 1u);
    g_sess.Teardown();
    CheckU32("adopt td no surfaces", static_cast<UINT32>(g_fs.live_surface), 0u);
}

/* ------------------------------------------------------------------ *
 * F. HEVC（hvcC + 真实 ring 公式 + DPB 提示）
 * ------------------------------------------------------------------ */
void TestHevcCreate()
{
    UINT32 hvps = 0u;
    UINT32 hsps = 0u;
    /* 可见 1920x1080 ⇒ coded 1920x1088（conf_win_bottom=4），与真机 1080p 流一致。 */
    const UINT32 hvcc_len = BuildHvcC(g_ring, Spec(1920u, 1080u), &hvps, &hsps);
    CheckI32("hevc create",
             BootAndCreate(0x420000u, 1920u, 1088u, 3u, 4u, hvcc_len, 4u, nullptr, 0u),
             kD5500Ok);
    Check("hevc flag", g_sess.is_hevc());
    CheckU32("hevc open codec", g_fb.open_codec, 3u);
    /* v141：1920x1088 ⇒ (2*2088960)&~3 = 4,177,920 (0x3FC000)，1 MiB 只是下限。 */
    CheckU32("hevc ring size formula", g_sess.ring_size(), 0x3FC000u);
    /* [4B sc][VPS][4B sc][SPS][4B sc][PPS]（VPS 是 6 字节占位，SPS 真实生成） */
    CheckU32("hevc dpb hint", g_sess.param_sets_len(), 4u + hvps + 4u + hsps + 4u + 3u);
    abi::CreateDecodeDeviceOut cout;
    Zero(cout);
    CheckU32("hevc nal len", static_cast<UINT32>(g_sess.nal_length_size()), 4u);
    /* HEVC 不拒绝 drmFlags（只有 H.264 拒绝）：用映射槽验证判定分支。 */
    abi::MapPixelBufferIn min;
    abi::MapPixelBufferOut mout;
    Zero(min);
    Zero(mout);
    min.slot = 0u;
    min.ioSurfaceId = kSurfPixAId;
    CheckI32("hevc map", g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout),
                                                     nullptr), kD5500Ok);
    abi::DecodeFrameIn din;
    abi::DecodeFrameOut dout;
    Zero(din);
    Zero(dout);
    din.drmFlags = 7u;   /* HEVC 路径不检查 */
    din.bitstreamSize = 1u;   /* 但长度前缀(4B) 不足 → 转换失败，绝不越界 */
    din.pixelBufferId = 0u;
    din.ringOffset = hvcc_len + 8u;
    din.ringSize = g_sess.ring_size();
    CheckI32("hevc drm not rejected", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                               sizeof(dout)), kD5500Ok);
    CheckU32("hevc short bitstream error", dout.error, 0x139u);
    g_sess.Teardown();
}

/* ------------------------------------------------------------------ *
 * G. caller scratch 太小 → 回退 alloc_scratch；scratch 复用
 * ------------------------------------------------------------------ */
void TestScratchFallback()
{
    static UINT8 tiny[8];
    static const UINT8 idr[] = { 0x65, 0x01, 0x02, 0x03 };
    const UINT32 avcc_len = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);
    CheckI32("tiny-scratch create",
             BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc_len, 4u, tiny, sizeof(tiny)),
             kD5500Ok);
    abi::MapPixelBufferIn min;
    abi::MapPixelBufferOut mout;
    Zero(min);
    Zero(mout);
    min.slot = 0u;
    min.ioSurfaceId = kSurfPixAId;
    CheckI32("tiny-scratch map", g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout,
                                                             sizeof(mout), nullptr), kD5500Ok);

    const UINT32 off = 0x200u;
    const UINT32 flen = AppendAvccNal(g_ring, off, idr, static_cast<UINT32>(sizeof(idr))) - off;
    abi::DecodeFrameIn din;
    abi::DecodeFrameOut dout;
    for (UINT32 f = 0; f < 2u; ++f) {
        Zero(din);
        Zero(dout);
        din.bitstreamSize = flen;
        din.frameIndex = f;
        din.pixelBufferId = 0u;
        din.ringOffset = off;
        din.ringSize = g_sess.ring_size();
        CheckI32("tiny-scratch decode", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                                 sizeof(dout)), kD5500Ok);
        CheckU32("tiny-scratch decode error", dout.error, 0u);
    }
    CheckU32("tiny-scratch alloc once", static_cast<UINT32>(g_fb.alloc_calls), 1u);
    CheckU32("tiny-scratch frames", g_sess.frames_decoded(), 2u);
    g_sess.Teardown();
    CheckU32("tiny-scratch freed", static_cast<UINT32>(g_fb.free_calls), 1u);

    /* 完全没有 scratch 来源 → 解码失败但会话不坏（错误进记录） */
    g_allow_alloc = 0;
    const INT32 nsrc = BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc_len, 4u,
                                     nullptr, 0u);
    g_allow_alloc = 1;
    CheckI32("no-scratch create", nsrc, kD5500Ok);
    Zero(min);
    Zero(mout);
    min.slot = 0u;
    min.ioSurfaceId = kSurfPixAId;
    CheckI32("no-scratch map", g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout,
                                                           sizeof(mout), nullptr), kD5500Ok);
    Zero(din);
    Zero(dout);
    din.bitstreamSize = flen;
    din.frameIndex = 0u;
    din.pixelBufferId = 0u;
    din.ringOffset = off;
    din.ringSize = g_sess.ring_size();
    CheckIor("no-scratch decode", g_sess.HandleDecodeFrame(&din, sizeof(din), &dout,
                                                           sizeof(dout)), 0xE00002BDu);
    CheckU32("no-scratch decode error", dout.error, 0x13Cu);
    g_sess.Teardown();
}

/* ------------------------------------------------------------------ *
 * H. sel3/sel4 越态
 * ------------------------------------------------------------------ */
void TestStateErrorsForPool()
{
    InitFakes(0x110000u);
    CheckI32("pool-state init", BootSession(nullptr, 0u), kD5500Ok);
    abi::MapPixelBufferIn min;
    abi::MapPixelBufferOut mout;
    abi::UnmapPixelBufferIn uin;
    abi::UnmapPixelBufferOut uout;
    Zero(min);
    Zero(mout);
    Zero(uin);
    Zero(uout);
    min.slot = 0u;
    min.ioSurfaceId = kSurfPixAId;
    CheckIor("map in kOpen", g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout,
                                                         sizeof(mout), nullptr), 0xE00002CDu);
    CheckU32("map in kOpen status", mout.status, 0x138u);
    uin.slot = 0u;
    CheckIor("unmap in kOpen", g_sess.HandleUnmapPixelBuffer(&uin, sizeof(uin), &uout,
                                                             sizeof(uout)), 0xE00002CDu);
    CheckU32("unmap in kOpen status", uout.status, 0x138u);
    g_sess.Teardown();
}

/* ------------------------------------------------------------------ *
 * I. v140：真实 1080p codec/参数集格式矩阵
 * ------------------------------------------------------------------ */
void TestV140CodecMatrix()
{
    /* 1) codec 2 = 'avc1'，1080x1920，44 字节 avcC（Format B）。 */
    /* sel0 从 ring surface 的 base 读 init_bytes，所以配置记录必须写进 g_ring。 */
    SpxSpec spec1080x1920 = Spec(1080u, 1920u);
    spec1080x1920.profile = 100u;              /* 真机 1080p avc1 是 High profile */
    UINT32 sps1080 = 0u;
    const UINT32 avcc44_len = BuildAvcC(g_ring, spec1080x1920, &sps1080);
    /* v139 现场那份 avcC 是 44 字节（29B SPS + 4B PPS）。v144 起 SPS 必须真实合法，
     * 长度随几何变化，所以这里断言**记录结构**（8B 头 + 1 SPS + 3B PPS 头 + PPS）。 */
    CheckU32("v140 avcC record length", avcc44_len, 8u + sps1080 + 3u + 4u);
    CheckI32("v140 avc1 1080x1920 avcC create",
             BootAndCreate(0x420000u, 1080u, 1920u, 2u, 4u, avcc44_len, 4u, nullptr, 0u),
             kD5500Ok);
    Check("v140 avc1 not hevc", !g_sess.is_hevc());
    /* v141：真实 1080x1920 ring = 4,147,200 (0x3F4800)，live ring_surf = 0x405000。
     * 这里用 0x420000 surface（= page_align(ring + 0x10000) 的上取整）跑通 sel0。 */
    CheckU32("v140 avc1 1080x1920 ring", g_sess.ring_size(), 4147200u);
    CheckU32("v140 avc1 open codec", g_fb.open_codec, 2u);
    CheckU32("v140 avc1 parsed param sets", g_sess.param_sets_len(), 4u + sps1080 + 4u + 4u);
    g_sess.Teardown();

    /* 2) 同样 44 字节，但 ring 里是裸 [4B len][SPS/PPS]（Format C）。 */
    UINT32 raw_sps = 0u;
    const UINT32 raw44_len = BuildLengthPrefixed44(g_ring, spec1080x1920, &raw_sps);
    CheckU32("v140 raw record length", raw44_len, 4u + raw_sps + 4u + 4u);
    CheckI32("v140 avc1 1080x1920 length-prefixed create",
             BootAndCreate(0x420000u, 1080u, 1920u, 2u, 4u, raw44_len, 4u, nullptr, 0u),
             kD5500Ok);
    Check("v140 raw record not hevc", !g_sess.is_hevc());
    CheckU32("v140 raw record param sets", g_sess.param_sets_len(), 4u + raw_sps + 4u + 4u);
    g_sess.Teardown();

    /* 3) codec 3 = 'hvc1'，1080p 与 avc1 共用同一 ring 公式。 */
    UINT32 hv_mtx_vps = 0u;
    UINT32 hv_mtx_sps = 0u;
    const UINT32 hvcc_len = BuildHvcC(g_ring, spec1080x1920, &hv_mtx_vps, &hv_mtx_sps);
    CheckI32("v140 hvc1 1080x1920 create",
             BootAndCreate(0x420000u, 1080u, 1920u, 3u, 4u, hvcc_len, 4u, nullptr, 0u),
             kD5500Ok);
    Check("v140 hvc1 flag", g_sess.is_hevc());
    CheckU32("v140 hvc1 open codec", g_fb.open_codec, 3u);
    CheckU32("v140 hvc1 1080x1920 ring", g_sess.ring_size(), 4147200u);
    g_sess.Teardown();

    /* 3b) v140 live 实测几何：720x1280 的 ring 必须是 3,686,400 (0x384000)，
     *     ring_surf = page_align(+0x10000) = 0x394000 —— 与真机日志逐字节一致。 */
    const UINT32 avcc_len720 = BuildAvcC(g_ring, Spec(720u, 1280u), nullptr);
    CheckI32("v140 avc1 720x1280 create",
             BootAndCreate(0x394000u, 720u, 1280u, 2u, 4u, avcc_len720, 4u, nullptr, 0u),
             kD5500Ok);
    CheckU32("v140 avc1 720x1280 ring", g_sess.ring_size(), 3686400u);
    CheckU32("v140 avc1 720x1280 ring surf", g_sess.ring_surface_size(), 0x394000u);
    g_sess.Teardown();

    /* 4) codec 0/1/4+ 在 sel0 就被 0x136 拒绝，且不碰 IOSurface。 */
    const UINT32 avcc_len = BuildAvcC(g_ring, spec1080x1920, nullptr);
    const UINT8 bad_codecs[3] = { 0u, 1u, 4u };
    for (UINT32 i = 0u; i < 3u; ++i) {
        InitFakes(0x110000u);
        CheckI32("v140 unsupported codec boot", BootSession(nullptr, 0u), kD5500Ok);
        abi::SetCallbackIn cb;
        abi::SetCallbackOut cbo;
        Zero(cb);
        Zero(cbo);
        cb.callback = 0x1234u;
        cb.refCon = 0x5678u;
        CheckI32("v140 unsupported codec setcb",
                 g_sess.HandleSetCallback(&cb, sizeof(cb), &cbo, sizeof(cbo)), kD5500Ok);
        abi::CreateDecodeDeviceIn in;
        abi::CreateDecodeDeviceOut out;
        Zero(out);
        FillCreate(&in, 1080u, 1920u, bad_codecs[i], 4u, avcc_len, kSurfRingId, 4u);
        CheckIor("v140 unsupported codec rejected",
                 g_sess.HandleCreateDecodeDevice(&in, sizeof(in), &out, sizeof(out), nullptr),
                 0x136u);
        CheckU32("v140 unsupported codec no map", static_cast<UINT32>(g_fs.live_surface), 0u);
        g_sess.Teardown();
    }
}

/* ------------------------------------------------------------------ *
 * J. v144：sel0 用真实 SPS 填 CreateDecodeDeviceOut + 能力准入
 * ------------------------------------------------------------------ *
 * 这一节覆盖 v144 Wave 2 的两条硬要求：
 *   - 准入通过时必须把真实几何/chroma/位深填进 `+0x10..+0x43`（`+0x30 == 1` 就是
 *     iPadOS 拿 `'420v'` 而不是 `'L008'` 的判据）；
 *   - 准入不通过（Main10 / 4:2:2 / 场编码）必须回 0x136，且 ring surface 干净
 *     解映射、状态停在 kCallbackSet（iPadOS 于是优雅退回 CPU 软解）。
 */
void TestSpsFillH264()
{
    /* 1) H.264 1280x720 8-bit 4:2:0：+0x10/+0x14 是宏块数（80 × 45）。 */
    UINT32 sps_len = 0u;
    const UINT32 avcc = BuildAvcC(g_ring, Spec(1280u, 720u), &sps_len);
    abi::CreateDecodeDeviceOut out;
    Zero(out);
    CheckI32("sps720 create",
             BootAndCreateOut(0x394000u, 1280u, 720u, 2u, 4u, avcc, 4u, nullptr, 0u, &out),
             kD5500Ok);
    Check("sps720 sps parsed", g_sess.sps().valid);
    CheckU32("sps720 sps nal len", g_sess.sps().codec, 2u);
    CheckU32("sps720 chroma", OutU32(&out, 0x30u), 1u);
    CheckU32("sps720 w_mbs", OutU32(&out, 0x10u), 80u);
    CheckU32("sps720 h_mbs", OutU32(&out, 0x14u), 45u);
    CheckU32("sps720 px_w", OutU32(&out, 0x3Cu), 1280u);
    CheckU32("sps720 px_h", OutU32(&out, 0x40u), 720u);
    CheckU32("sps720 crop flag", OutU32(&out, 0x18u), 0u);
    CheckU32("sps720 full range", OutU32(&out, 0x2Cu), 0u);
    CheckU32("sps720 bd luma", OutU32(&out, 0x34u), 0u);
    CheckU32("sps720 bd chroma", OutU32(&out, 0x38u), 0u);
    CheckU32("sps720 sessionId", OutU32(&out, 0x08u), 0x1234u);
    CheckU32("sps720 field_000", OutU32(&out, 0x00u), 18u);   /* 1280 >= 0x500 ⇒ 18 */
    CheckU32("sps720 +0x04 zero", OutU32(&out, 0x04u), 0u);
    CheckU32("sps720 +0x0C zero", OutU32(&out, 0x0Cu), 0u);
    CheckU32("sps720 +0x44 zero", OutU32(&out, 0x44u), 0u);
    CheckU32("sps720 display height", g_sess.sps().display_height, 720u);
    g_sess.Teardown();

    /* 2) H.264 1920x1080：coded 1920x1088，frame_crop_bottom_offset 原样（未乘）为 4。 */
    const UINT32 avcc1080 = BuildAvcC(g_ring, Spec(1920u, 1080u), nullptr);
    Zero(out);
    CheckI32("sps1080 create",
             BootAndCreateOut(0x420000u, 1920u, 1080u, 2u, 4u, avcc1080, 4u, nullptr, 0u, &out),
             kD5500Ok);
    CheckU32("sps1080 crop flag", OutU32(&out, 0x18u), 1u);
    CheckU32("sps1080 crop_b raw", OutU32(&out, 0x28u), 4u);
    CheckU32("sps1080 px_w", OutU32(&out, 0x3Cu), 1920u);
    CheckU32("sps1080 px_h", OutU32(&out, 0x40u), 1088u);
    CheckU32("sps1080 chroma", OutU32(&out, 0x30u), 1u);
    CheckU32("sps1080 display height", g_sess.sps().display_height, 1080u);
    g_sess.Teardown();

    /* 3) VUI full_range：解析到就填 +0x2C（无 VUI 时 0，见用例 1）。 */
    const UINT32 avcc_fr = BuildAvcC(g_ring, Spec(1280u, 720u), nullptr);
    Zero(out);
    CheckI32("sps full_range create",
             BootAndCreateOut(0x394000u, 1280u, 720u, 2u, 4u, avcc_fr, 4u, nullptr, 0u, &out),
             kD5500Ok);
    CheckU32("sps full_range", OutU32(&out, 0x2Cu), 0u);
    g_sess.Teardown();

    /* 4) ring 里没有任何参数集（init_bytes == 0）⇒ 解不出 SPS ⇒ 0x136 且 ring 解映射。 */
    Zero(out);
    CheckIor("sps missing create",
             BootAndCreateOut(0x110000u, 320u, 240u, 2u, 4u, 0u, 4u, nullptr, 0u, &out), 0x136u);
    Check("sps missing state stays callbackset",
          g_sess.state() == abi::D5500ClientState::kCallbackSet);
    CheckU32("sps missing no live surface", static_cast<UINT32>(g_fs.live_surface), 0u);
    CheckU32("sps missing ring unmapped", static_cast<UINT32>(g_fs.unmap_calls), 1u);
    CheckU32("sps missing ring size reset", g_sess.ring_size(), 0u);
    CheckU32("sps missing param sets reset", g_sess.param_sets_len(), 0u);
    Check("sps missing sps cleared", !g_sess.sps().valid);
    CheckU32("sps missing open not called", static_cast<UINT32>(g_fb.open_calls), 0u);
    g_sess.Teardown();

    /* 5) **v143 的占位 SPS**（4 字节 {0x67,0x42,0x00,0x1E}）现在必须被解析这一层拒掉：
     *    avcC 容器本身合法，所以走到 ParseSpsForCodec 才失败 ⇒ 同样是 0x136。 */
    static const UINT8 bad_sps[] = { 0x67, 0x42, 0x00, 0x1E };
    UINT32 k = 0u;
    g_ring[k++] = 1u;                                  /* configurationVersion */
    g_ring[k++] = 0x42u;                               /* profile */
    g_ring[k++] = 0u;
    g_ring[k++] = 0x1Eu;                               /* level */
    g_ring[k++] = 0xFFu;                               /* lengthSizeMinusOne = 3 */
    g_ring[k++] = 0xE1u;                               /* numOfSps = 1 */
    g_ring[k++] = 0u;
    g_ring[k++] = static_cast<UINT8>(sizeof(bad_sps));
    std::memcpy(g_ring + k, bad_sps, sizeof(bad_sps));
    k += static_cast<UINT32>(sizeof(bad_sps));
    g_ring[k++] = 0u;                                  /* numOfPps = 0 */
    Zero(out);
    CheckIor("sps truncated create",
             BootAndCreateOut(0x110000u, 320u, 240u, 2u, 4u, k, 4u, nullptr, 0u, &out), 0x136u);
    Check("sps truncated state stays callbackset",
          g_sess.state() == abi::D5500ClientState::kCallbackSet);
    CheckU32("sps truncated no live surface", static_cast<UINT32>(g_fs.live_surface), 0u);
    CheckU32("sps truncated ring unmapped", static_cast<UINT32>(g_fs.unmap_calls), 1u);
    CheckU32("sps truncated open not called", static_cast<UINT32>(g_fb.open_calls), 0u);
    g_sess.Teardown();
}

void TestSpsFillHevc()
{
    /* 1) HEVC 1280x720 8-bit 4:2:0 */
    const UINT32 hvcc720 = BuildHvcC(g_ring, Spec(1280u, 720u), nullptr, nullptr);
    abi::CreateDecodeDeviceOut out;
    Zero(out);
    CheckI32("hevc720 create",
             BootAndCreateOut(0x394000u, 1280u, 720u, 3u, 4u, hvcc720, 4u, nullptr, 0u, &out),
             kD5500Ok);
    CheckU32("hevc720 chroma", OutU32(&out, 0x30u), 1u);
    CheckU32("hevc720 px_w", OutU32(&out, 0x3Cu), 1280u);
    CheckU32("hevc720 px_h", OutU32(&out, 0x40u), 720u);
    CheckU32("hevc720 w_mbs", OutU32(&out, 0x10u), 80u);
    CheckU32("hevc720 crop flag", OutU32(&out, 0x18u), 0u);
    CheckU32("hevc720 sessionId", OutU32(&out, 0x08u), 0x1234u);
    g_sess.Teardown();

    /* 2) HEVC 1920x1080：conf_win_bottom=4 在 Fill 里乘 SubHeightC(2) ⇒ +0x28 == 8（乘过）。 */
    const UINT32 hvcc1080 = BuildHvcC(g_ring, Spec(1920u, 1080u), nullptr, nullptr);
    Zero(out);
    CheckI32("hevc1080 create",
             BootAndCreateOut(0x420000u, 1920u, 1080u, 3u, 4u, hvcc1080, 4u, nullptr, 0u, &out),
             kD5500Ok);
    CheckU32("hevc1080 chroma", OutU32(&out, 0x30u), 1u);
    CheckU32("hevc1080 crop flag", OutU32(&out, 0x18u), 1u);
    CheckU32("hevc1080 crop_b x2", OutU32(&out, 0x28u), 8u);
    CheckU32("hevc1080 px_w", OutU32(&out, 0x3Cu), 1920u);
    CheckU32("hevc1080 px_h", OutU32(&out, 0x40u), 1088u);
    CheckU32("hevc1080 w_mbs", OutU32(&out, 0x10u), 120u);
    CheckU32("hevc1080 h_mbs", OutU32(&out, 0x14u), 68u);
    CheckU32("hevc1080 display height", g_sess.sps().display_height, 1080u);
    g_sess.Teardown();
}

void TestSpsRejectHevcMain10()
{
    SpxSpec spec = Spec(1280u, 720u);
    spec.bd = 2u;                                  /* Main10：P010 输出面还没落地 */
    const UINT32 hvcc = BuildHvcC(g_ring, spec, nullptr, nullptr);
    abi::CreateDecodeDeviceOut out;
    Zero(out);
    CheckIor("main10 create",
             BootAndCreateOut(0x394000u, 1280u, 720u, 3u, 4u, hvcc, 4u, nullptr, 0u, &out), 0x136u);
    Check("main10 state stays callbackset",
          g_sess.state() == abi::D5500ClientState::kCallbackSet);
    CheckU32("main10 no live surface", static_cast<UINT32>(g_fs.live_surface), 0u);
    CheckU32("main10 ring mapped once", static_cast<UINT32>(g_fs.map_calls), 1u);
    CheckU32("main10 ring unmapped once", static_cast<UINT32>(g_fs.unmap_calls), 1u);
    CheckU32("main10 no live map", static_cast<UINT32>(g_fs.live_map), 0u);
    CheckU32("main10 ring size reset", g_sess.ring_size(), 0u);
    CheckU32("main10 ring surface zeroed", g_sess.ring_surface_size(), 0u);
    CheckU32("main10 param sets reset", g_sess.param_sets_len(), 0u);
    Check("main10 sps cleared", !g_sess.sps().valid);
    CheckU32("main10 open not called", static_cast<UINT32>(g_fb.open_calls), 0u);
    CheckU32("main10 out not filled", OutU32(&out, 0x30u), 0u);
    g_sess.Teardown();
}

void TestSpsRejectH264Chroma422Interlaced()
{
    /* 4:2:2：IRIS2 没有对应输出面，AdmitStream 判 kAdmitUnsupportedChroma(-3)。 */
    SpxSpec c422 = Spec(1920u, 1080u);
    c422.chroma = 2u;
    const UINT32 avcc422 = BuildAvcC(g_ring, c422, nullptr);
    abi::CreateDecodeDeviceOut out;
    Zero(out);
    CheckIor("h264 422 create",
             BootAndCreateOut(0x420000u, 1920u, 1080u, 2u, 4u, avcc422, 4u, nullptr, 0u, &out),
             0x136u);
    Check("h264 422 state stays callbackset",
          g_sess.state() == abi::D5500ClientState::kCallbackSet);
    CheckU32("h264 422 no live surface", static_cast<UINT32>(g_fs.live_surface), 0u);
    CheckU32("h264 422 ring unmapped", static_cast<UINT32>(g_fs.unmap_calls), 1u);
    CheckU32("h264 422 no live map", static_cast<UINT32>(g_fs.live_map), 0u);
    CheckU32("h264 422 out not filled", OutU32(&out, 0x30u), 0u);
    g_sess.Teardown();

    /* 场编码：frame_mbs_only=0（coded 1280x704 = 22 个 map unit），判 -5。 */
    SpxSpec il = Spec(1280u, 704u);
    il.interlaced = 1u;
    const UINT32 avcc_il = BuildAvcC(g_ring, il, nullptr);
    Zero(out);
    CheckIor("h264 interlaced create",
             BootAndCreateOut(0x400000u, 1280u, 704u, 2u, 4u, avcc_il, 4u, nullptr, 0u, &out),
             0x136u);
    Check("h264 interlaced state stays callbackset",
          g_sess.state() == abi::D5500ClientState::kCallbackSet);
    CheckU32("h264 interlaced no live surface", static_cast<UINT32>(g_fs.live_surface), 0u);
    CheckU32("h264 interlaced ring unmapped", static_cast<UINT32>(g_fs.unmap_calls), 1u);
    CheckU32("h264 interlaced out not filled", OutU32(&out, 0x30u), 0u);
    g_sess.Teardown();
}

void TestMonoThenL008Surface()
{
    static const UINT8 idr[] = { 0x65, 0x88, 0x84, 0x00, 0x10, 0x20, 0x30, 0x40 };

    /* 单色 8-bit：chroma_format_idc=0，必须被接受，且 +0x30 == 0。 */
    SpxSpec mono = Spec(320u, 240u);
    mono.chroma = 0u;
    const UINT32 avcc = BuildAvcC(g_ring, mono, nullptr);
    abi::CreateDecodeDeviceOut out;
    Zero(out);
    CheckI32("mono create",
             BootAndCreateOut(0x110000u, 320u, 240u, 2u, 4u, avcc, 4u, nullptr, 0u, &out),
             kD5500Ok);
    CheckU32("mono chroma", OutU32(&out, 0x30u), 0u);
    CheckU32("mono px_w", OutU32(&out, 0x3Cu), 320u);
    CheckU32("mono px_h", OutU32(&out, 0x40u), 240u);

    /* 目标面就是 iPadOS 单色路径上的 'L008'（8bpp 单平面，plane_count == 0）。 */
    ConfigurePixelSurf(1, kSurfPixAId, g_pix_a, kPixelBufSize, kPixelFmtL008, 0u,
                       kFrameWidth, kFrameHeight);
    abi::MapPixelBufferIn min;
    abi::MapPixelBufferOut mout;
    Zero(min);
    Zero(mout);
    min.slot = 0u;
    min.ioSurfaceId = kSurfPixAId;
    CheckI32("mono map l008",
             g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout), nullptr),
             kD5500Ok);

    abi::DecodeFrameOut dout;
    CheckI32("mono decode l008", SubmitFrame(idr, static_cast<UINT32>(sizeof(idr)), 0u, 0x100u,
                                             &dout), kD5500Ok);
    CheckU32("mono decode error", dout.error, 0u);
    CheckU32("mono frames", g_sess.frames_decoded(), 1u);
    CheckU32("mono notify", static_cast<UINT32>(g_fb.notify_calls), 1u);
    /* 只写 luma：首/末像素与源 Y 平面一致，UV 区（64×32 之后）一个字节都没动。 */
    Check("mono y first", g_pix_a[0] == g_nv12[0]);
    Check("mono y last",
          g_pix_a[(kFrameHeight - 1u) * kFrameWidth + (kFrameWidth - 1u)] ==
              g_nv12[(kFrameHeight - 1u) * 512u + (kFrameWidth - 1u)]);
    CheckU32("mono uv untouched", g_pix_a[kFrameWidth * kFrameHeight], 0u);
    g_sess.Teardown();
}

void TestUnsupportedSurfaceFormatX420()
{
    static const UINT8 idr[] = { 0x65, 0x88, 0x84, 0x00, 0x10, 0x20, 0x30, 0x40 };

    const UINT32 avcc = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);
    CheckI32("x420 create",
             BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc, 4u, nullptr, 0u), kD5500Ok);

    /* 'x420' = 10bit P010 双平面：本版还没有 16bit 行拷贝路径，必须**干净失败**。 */
    ConfigurePixelSurf(1, kSurfPixAId, g_pix_a, kPixelBufSize, kPixelFmtX420, 2u,
                       kFrameWidth, kFrameHeight);
    abi::MapPixelBufferIn min;
    abi::MapPixelBufferOut mout;
    Zero(min);
    Zero(mout);
    min.slot = 0u;
    min.ioSurfaceId = kSurfPixAId;
    CheckI32("x420 map", g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout),
                                                     nullptr), kD5500Ok);
    const int unlock_before = g_fs.unlock_calls;

    abi::DecodeFrameOut dout;
    const INT32 rc = SubmitFrame(idr, static_cast<UINT32>(sizeof(idr)), 0u, 0x100u, &dout);
    /* ABI 语义（kext 同款）：帧级失败仍返回 0，失败原因只写进 out->error。所以“没成功”
     * 的判据是 error / 计数 / 副作用，而不是 externalMethod 的返回码。 */
    CheckI32("x420 decode rc", rc, kD5500Ok);
    Check("x420 decode not success", dout.error != 0u);
    CheckU32("x420 decode error", dout.error, 0x13Bu);
    CheckU32("x420 errors counted", g_sess.decode_errors(), 1u);
    CheckU32("x420 frames", g_sess.frames_decoded(), 0u);
    /* v151：拷贝失败也要发一次 status = 0x13B 的异步回调并落记录。 */
    CheckU32("x420 notify", static_cast<UINT32>(g_fb.notify_calls), 1u);
    CheckU32("x420 notify status", static_cast<UINT32>(g_fb.n_status), 0x13Bu);
    CheckU32("x420 notify slot", static_cast<UINT32>(g_fb.n_slot), 0u);
    CheckU32("x420 record error",
             *reinterpret_cast<const UINT32 *>(g_ring + g_sess.ring_size() + 0x88u), 0x13Bu);
    CheckU32("x420 release", static_cast<UINT32>(g_fb.release_calls), 1u);
    /* 像素面仍然一个字节都没标脏；只多了 ring 记录镜像那一次 MarkDirty。 */
    Check("x420 only ring record dirty", g_fs.unlock_calls == unlock_before + 1);
    CheckU32("x420 nothing written", g_pix_a[0], 0u);
    g_sess.Teardown();
}

/* ------------------------------------------------------------------ *
 * I. v151：真机 0x10000 尾部 ⇒ 63 槽记录环
 * ------------------------------------------------------------------ *
 * 21H461 `H264H8.videodecoder` @0x20187fc48 的 `smaddl x1, w28, #0x410, x8`
 * 证明客户端在异步回调/乱序重放那一刻按 `base + ringSize + 0x410*args[2]`
 * 现读记录，且对 args[2] **没有掩码**。所以 64 KiB 尾部必须用满 63 槽：
 * frameIndex 0..62 各占一槽（frame 16 不再覆盖 frame 0），第 63 帧才回绕。
 * 同时验证失败帧也写 0x410 记录（error != 0）并回调 status = err_code。 */
void TestRing63RecordSlots()
{
    static const UINT8 idr[] = { 0x65, 0x88, 0x84, 0x00, 0x10, 0x20, 0x30, 0x40 };
    static const UINT8 non_idr[] = { 0x41, 0x9A, 0x00, 0x11, 0x22 };

    const UINT32 avcc_len = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);
    CheckI32("ring63 create",
             BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc_len, 4u, nullptr, 0u),
             kD5500Ok);
    const UINT32 ring_size = g_sess.ring_size();
    CheckU32("ring63 ring size", ring_size, 0x100000u);
    /* 真机用户态分配 = page_align(ringSize + 0x10000) ⇒ 尾部正好 64 KiB。 */
    CheckU32("ring63 tail is 64 KiB", g_sess.ring_surface_size() - ring_size, 0x10000u);
    CheckU32("ring63 record count", g_sess.record_count(), 63u);

    abi::MapPixelBufferIn min;
    abi::MapPixelBufferOut mout;
    Zero(min);
    Zero(mout);
    min.slot = 0u;
    min.ioSurfaceId = kSurfPixAId;
    CheckI32("ring63 map", g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout),
                                                       nullptr), kD5500Ok);

    for (UINT32 f = 0u; f < 64u; ++f) {
        const UINT32 expected_slot = f % 63u;
        const UINT8 *nal = (f == 0u) ? idr : non_idr;
        const UINT32 nal_len = (f == 0u) ? static_cast<UINT32>(sizeof(idr))
                                         : static_cast<UINT32>(sizeof(non_idr));
        abi::DecodeFrameOut dout;
        CheckI32("ring63 decode rc", SubmitFrame(nal, nal_len, f, 0x100u, &dout), kD5500Ok);
        CheckU32("ring63 decode error", dout.error, 0u);
        CheckU32("ring63 notify count", static_cast<UINT32>(g_fb.notify_calls), f + 1u);
        CheckU32("ring63 notify frame", static_cast<UINT32>(g_fb.n_frame), f);
        CheckU32("ring63 notify status", static_cast<UINT32>(g_fb.n_status), 0u);
        /* args[2] 必须逐帧等于 frameIndex % 63：0..62 是互不重叠的 63 个槽，
         * 第 63 帧才是 0。 */
        CheckU32("ring63 notify slot", static_cast<UINT32>(g_fb.n_slot), expected_slot);
        const UINT32 rec_off = ring_size + 0x410u * expected_slot;
        CheckU32("ring63 record offset", g_sess.RingRecordOffset(f), rec_off);
        Check("ring63 record mirror", std::memcmp(&dout, g_ring + rec_off, sizeof(dout)) == 0);
        CheckU32("ring63 record frame echo",
                 *reinterpret_cast<const UINT32 *>(g_ring + rec_off + 0x90u), f);
        CheckU32("ring63 record error field",
                 *reinterpret_cast<const UINT32 *>(g_ring + rec_off + 0x88u), 0u);
    }
    CheckU32("ring63 frames", g_sess.frames_decoded(), 64u);
    CheckU32("ring63 no decode errors", g_sess.decode_errors(), 0u);
    CheckU32("ring63 record writes", g_sess.record_writes(), 64u);

    /* 失败帧：frame 64 → 槽 1；记录必须带 error=0x13A，回调 status 同为 0x13A。 */
    g_fb.fail_decode = 1;
    abi::DecodeFrameOut bad;
    const INT32 brc = SubmitFrame(non_idr, static_cast<UINT32>(sizeof(non_idr)), 64u, 0x200u,
                                  &bad);
    g_fb.fail_decode = 0;
    CheckI32("ring63 fail rc", brc, kD5500Ok);
    CheckU32("ring63 fail error", bad.error, 0x13Au);
    CheckU32("ring63 fail notify status", static_cast<UINT32>(g_fb.n_status), 0x13Au);
    CheckU32("ring63 fail notify slot", static_cast<UINT32>(g_fb.n_slot), 64u % 63u);
    const UINT32 fail_off = ring_size + 0x410u * (64u % 63u);
    CheckU32("ring63 fail record error",
             *reinterpret_cast<const UINT32 *>(g_ring + fail_off + 0x88u), 0x13Au);
    CheckU32("ring63 fail record frame echo",
             *reinterpret_cast<const UINT32 *>(g_ring + fail_off + 0x90u), 64u);
    CheckU32("ring63 fail record bytes",
             *reinterpret_cast<const UINT32 *>(g_ring + fail_off + 0xA0u),
             static_cast<UINT32>(4u + sizeof(non_idr)));
    CheckU32("ring63 fail frame counter", g_sess.frames_decoded(), 64u);
    CheckU32("ring63 fail errors", g_sess.decode_errors(), 1u);
    CheckU32("ring63 fail record writes", g_sess.record_writes(), 65u);
    g_sess.Teardown();
    CheckU32("ring63 td no surfaces", static_cast<UINT32>(g_fs.live_surface), 0u);
}

/* ------------------------------------------------------------------ *
 * I. v143 逐阶段微秒 trace
 * ------------------------------------------------------------------ *
 * 注入一个**确定性步进时钟**：now_us 每次调用取脚本里的下一个值，于是 t0..t4 的差值
 * 就是测试写死的四个微秒数，与真实时钟、机器快慢完全无关。断言 frames / 每阶段
 * sum / max / last 与 on_frame_perf 回调的每一次调用（含累计和）；
 * 最后再用**不注入时钟**的会话跑一帧，证明零开销路径下 perf_ 恒 0（向后兼容）。 */
INT32 SubmitTraceFrame(UINT32 ring_offset, UINT32 frame_index, const UINT8 *nal, UINT32 nal_len)
{
    const UINT32 flen = AppendAvccNal(g_ring, ring_offset, nal, nal_len) - ring_offset;
    abi::DecodeFrameIn din;
    abi::DecodeFrameOut dout;
    Zero(din);
    Zero(dout);
    din.bitstreamSize = flen;
    din.frameIndex = frame_index;
    din.pixelBufferId = 0u;
    din.pixelBufferId2 = 0xFFFFFFFFu;
    din.ringOffset = ring_offset;
    din.ringSize = g_sess.ring_size();
    din.fps = 30u;
    return g_sess.HandleDecodeFrame(&din, sizeof(din), &dout, sizeof(dout));
}

void TestPerfTraceBreakdown()
{
    static const UINT8 idr[] = { 0x65, 0x88, 0x84, 0x00, 0x10, 0x20, 0x30, 0x40 };
    static const UINT8 non_idr[] = { 0x41, 0x9A, 0x00, 0x11, 0x22 };

    /* 帧路径的五个采样点，按 t0..t4 顺序消费脚本：
     *   帧 1：annexb +100、decode +4000、copy +500、dirty +50（total 4650）
     *   帧 2：annexb +200、decode +6000、copy +700、dirty +100（total 7000） */
    g_with_perf = 1;
    const UINT32 avcc_len = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);
    CheckI32("perf create",
             BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc_len, 4u, nullptr, 0u), kD5500Ok);

    abi::MapPixelBufferIn min;
    abi::MapPixelBufferOut mout;
    Zero(min);
    Zero(mout);
    min.slot = 0u;
    min.ioSurfaceId = kSurfPixAId;
    CheckI32("perf map slot", g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout),
                                                          nullptr), kD5500Ok);

    g_clock_script[0] = 1000ull;
    g_clock_script[1] = 1100ull;
    g_clock_script[2] = 5100ull;
    g_clock_script[3] = 5600ull;
    g_clock_script[4] = 5650ull;
    g_clock_script[5] = 20000ull;
    g_clock_script[6] = 20200ull;
    g_clock_script[7] = 26200ull;
    g_clock_script[8] = 26900ull;
    g_clock_script[9] = 27000ull;
    g_clock_count = 10u;

    CheckI32("perf decode f0", SubmitTraceFrame(0x100u, 0u, idr,
                                                static_cast<UINT32>(sizeof(idr))), kD5500Ok);
    CheckI32("perf decode f1", SubmitTraceFrame(0x200u, 1u, non_idr,
                                                static_cast<UINT32>(sizeof(non_idr))), kD5500Ok);
    /* 每帧恰好五次采样：多一次少一次都会让下面的差值断言失败。 */
    CheckU32("perf clock samples", g_clock_calls, 10u);

    const D5500PerfSnapshot &p = g_sess.perf();
    CheckU32("perf frames", p.frames, 2u);
    CheckU32("perf errors", p.errors, 0u);
    CheckU64("perf annexb sum", p.annexb_us_sum, 300ull);
    CheckU32("perf annexb max", p.annexb_us_max, 200u);
    CheckU64("perf decode sum", p.decode_us_sum, 10000ull);
    CheckU32("perf decode max", p.decode_us_max, 6000u);
    CheckU64("perf copy sum", p.copy_us_sum, 1200ull);
    CheckU32("perf copy max", p.copy_us_max, 700u);
    CheckU64("perf dirty sum", p.dirty_us_sum, 150ull);
    CheckU32("perf dirty max", p.dirty_us_max, 100u);
    CheckU64("perf total sum", p.total_us_sum, 11650ull);
    CheckU32("perf total max", p.total_us_max, 7000u);
    /* last_* 只描述最后一帧（帧 2）。 */
    CheckU32("perf last annexb", p.last_annexb_us, 200u);
    CheckU32("perf last decode", p.last_decode_us, 6000u);
    CheckU32("perf last copy", p.last_copy_us, 700u);
    CheckU32("perf last dirty", p.last_dirty_us, 100u);
    CheckU32("perf last total", p.last_total_us, 7000u);

    /* on_frame_perf 每完成一帧调用且只调用一次，参数就是同一组数字。 */
    CheckU32("perf callback calls", static_cast<UINT32>(g_fb.perf_calls), 2u);
    CheckU32("perf callback frame", g_fb.perf_frame_index, 1u);
    CheckU32("perf callback annexb", g_fb.perf_annexb_us, 200u);
    CheckU32("perf callback decode", g_fb.perf_decode_us, 6000u);
    CheckU32("perf callback copy", g_fb.perf_copy_us, 700u);
    CheckU32("perf callback dirty", g_fb.perf_dirty_us, 100u);
    CheckU32("perf callback total", g_fb.perf_total_us, 7000u);
    CheckU32("perf callback annexb sum", g_fb.perf_annexb_sum, 300u);
    CheckU32("perf callback total sum", g_fb.perf_total_sum, 11650u);
    g_sess.Teardown();

    /* 不注入时钟：同一段帧路径，perf_ 必须全 0，回调一次都不许被调用。 */
    g_with_perf = 0;
    const UINT32 avcc_len2 = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);
    CheckI32("perf create without clock",
             BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc_len2, 4u, nullptr, 0u), kD5500Ok);
    Zero(min);
    Zero(mout);
    min.slot = 0u;
    min.ioSurfaceId = kSurfPixAId;
    CheckI32("perf no-clock map slot",
             g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout), nullptr),
             kD5500Ok);
    CheckI32("perf no-clock decode", SubmitTraceFrame(0x100u, 0u, idr,
                                                      static_cast<UINT32>(sizeof(idr))),
             kD5500Ok);
    CheckU32("perf no-clock frame still decoded", g_sess.frames_decoded(), 1u);
    const D5500PerfSnapshot &q = g_sess.perf();
    CheckU32("perf no-clock frames", q.frames, 0u);
    CheckU64("perf no-clock annexb sum", q.annexb_us_sum, 0ull);
    CheckU64("perf no-clock decode sum", q.decode_us_sum, 0ull);
    CheckU64("perf no-clock copy sum", q.copy_us_sum, 0ull);
    CheckU64("perf no-clock dirty sum", q.dirty_us_sum, 0ull);
    CheckU64("perf no-clock total sum", q.total_us_sum, 0ull);
    CheckU32("perf no-clock last total", q.last_total_us, 0u);
    CheckU32("perf no-clock callback calls", static_cast<UINT32>(g_fb.perf_calls), 0u);
    g_sess.Teardown();
}

}  /* namespace */

/* ------------------------------------------------------------------ *
 * v152：零拷贝 NV12（定义在匿名 namespace 之后也可见其符号：匿名 namespace 的成员
 * 在全局作用域里可直接无限定名引用）。
 * ------------------------------------------------------------------ */

/* 角色同 SubmitFrame，但帧可以落到任意池槽（SubmitFrame 固定 slot 0）。 */
INT32 SubmitFrameSlot(const UINT8 *nal, UINT32 nal_len, UINT32 frame_index, UINT32 ring_offset,
                      UINT32 slot, abi::DecodeFrameOut *dout)
{
    const UINT32 flen = AppendAvccNal(g_ring, ring_offset, nal, nal_len) - ring_offset;
    abi::DecodeFrameIn din;
    Zero(din);
    Zero(*dout);
    din.bitstreamSize = flen;
    din.frameIndex = frame_index;
    din.pixelBufferId = slot;
    din.pixelBufferId2 = 0xFFFFFFFFu;
    din.ringOffset = ring_offset;
    din.ringSize = g_sess.ring_size();
    din.fps = 30u;
    return g_sess.HandleDecodeFrame(&din, sizeof(din), dout, sizeof(*dout));
}

INT32 MapSlot(UINT32 slot, UINT32 surface_id)
{
    abi::MapPixelBufferIn min;
    abi::MapPixelBufferOut mout;
    Zero(min);
    Zero(mout);
    min.slot = slot;
    min.ioSurfaceId = surface_id;
    return g_sess.HandleMapPixelBuffer(&min, sizeof(min), &mout, sizeof(mout), nullptr);
}

INT32 UnmapSlot(UINT32 slot)
{
    abi::UnmapPixelBufferIn uin;
    abi::UnmapPixelBufferOut uout;
    Zero(uin);
    Zero(uout);
    uin.slot = slot;
    return g_sess.HandleUnmapPixelBuffer(&uin, sizeof(uin), &uout, sizeof(uout));
}

/* 一块"形状与真机一致"的零拷贝目标面：bpr 精确等于 NV12_128 的 stride，UV 起点页对齐。 */
void ConfigureZcPixelSurf()
{
    FakeSurf &s = g_fs.surf[3];
    const UINT32 stride = AlignUp(kZcPixelW, 128u);
    const UINT32 y_scan = AlignUp(kZcPixelH, 32u);
    s.id = kSurfZcId;
    s.va = g_pix_zc;
    s.size = kZcPixelBufSize;
    s.width = kZcPixelW;
    s.height = kZcPixelH;
    s.pixel_format = kSurfaceNv12PixelFormat;
    s.plane_count = 2u;
    s.live = 0;
    s.planes[0].width = kZcPixelW;
    s.planes[0].height = kZcPixelH;
    s.planes[0].bytes_per_row = stride;
    s.planes[0].offset = 0u;
    s.planes[0].alloc_size = stride * y_scan;
    s.planes[1].width = kZcPixelW;
    s.planes[1].height = kZcPixelH / 2u;
    s.planes[1].bytes_per_row = stride;
    s.planes[1].offset = stride * y_scan;
    s.planes[1].alloc_size = kZcPixelBufSize - s.planes[1].offset;
    g_fs.surf_count = 4;
}

int EvIndex(int code, int from)
{
    for (int i = from; i < g_fs.event_count; ++i) {
        if (g_fs.events[i] == code) {
            return i;
        }
    }
    return -1;
}

/* J1. 9 号机 4K HEVC 的 coded 2176：sel0 必须按 SPS 的未裁剪几何开会话，显示尺寸照旧。
 * 旧行为（拿 2160 开会话）正是首帧 570 ms / 首帧后重建的根因。 */
void TestZeroCopyCodedHevcOpen()
{
    UINT32 hvps = 0u;
    UINT32 hsps = 0u;
    /* 真实形状：coded 3840x2176（CTU 对齐）+ conf_win_bottom 16 行 ⇒ 显示 3840x2160。 */
    const UINT32 hvcc_len = BuildHvcCEx(g_ring, Spec(3840u, 2160u), 3840u, 2176u, &hvps, &hsps);
    abi::CreateDecodeDeviceOut out;
    Zero(out);
    CheckI32("zc-hevc sel0",
             BootAndCreateOut(0x110000u, 3840u, 2160u, 3u, 4u, hvcc_len, 4u, nullptr, 0u, &out),
             kD5500Ok);
    CheckU32("zc-hevc open calls", static_cast<UINT32>(g_fb.open_calls), 1u);
    /* 核心断言：开会话用的是 SPS 的 coded 高度 2176，不是客户端报的显示高度 2160。 */
    CheckU32("zc-hevc open width is coded", g_fb.open_width, 3840u);
    CheckU32("zc-hevc open height is coded 2176", g_fb.open_height, 2176u);
    /* 对外语义不变：session 记录客户端报的显示几何，out 仍是 coded+crop 的既有形状。 */
    CheckU32("zc-hevc session display width", g_sess.width(), 3840u);
    CheckU32("zc-hevc session display height", g_sess.height(), 2160u);
    CheckU32("zc-hevc sps coded height", g_sess.sps().coded_height, 2176u);
    CheckU32("zc-hevc out px_w", OutU32(&out, 0x3Cu), 3840u);
    CheckU32("zc-hevc out px_h", OutU32(&out, 0x40u), 2176u);
    CheckU32("zc-hevc out w_mbs", OutU32(&out, 0x10u), 240u);
    CheckU32("zc-hevc out h_mbs (2176>>4)", OutU32(&out, 0x14u), 136u);
    CheckU32("zc-hevc out crop flag", OutU32(&out, 0x18u), 1u);
    CheckU32("zc-hevc out crop bottom luma rows", OutU32(&out, 0x28u), 16u);
    g_sess.Teardown();
}

/* J2. 零拷贝快路径 + 池化复用：同一槽第二帧不再重映射，copy = 0 us。 */
void TestZeroCopyFastPathAndReuse()
{
    static const UINT8 idr[] = { 0x65, 0x88, 0x84, 0x00, 0x10, 0x20, 0x30, 0x40 };
    static const UINT8 non_idr[] = { 0x41, 0x9A, 0x00, 0x11, 0x22 };
    const UINT32 avcc = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);

    g_zc_request = 1;
    g_with_perf = 1;
    CheckI32("zc-fast sel0",
             BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc, 4u, nullptr, 0u), kD5500Ok);
    Check("zc-fast hooks installed", g_with_zc == 1);
    /* v153：首次按需 SMMU 映射的帧采样五次：t0/t1/t_dec_start/t2/t4，把 map=4500us 从
     * dec=1000us 里拆出；稳态复用的后续帧仍只采样四次（t0/t1/t2/t4，copy 恒 0，map=0）。 */
    g_clock_script[0] = 1000ull;
    g_clock_script[1] = 2000ull;
    g_clock_script[2] = 6500ull;
    g_clock_script[3] = 7500ull;
    g_clock_script[4] = 9500ull;
    g_clock_script[5] = 10000ull;
    g_clock_script[6] = 11000ull;
    g_clock_script[7] = 12000ull;
    g_clock_script[8] = 14000ull;
    g_clock_count = 9u;

    ConfigureZcPixelSurf();
    const UINT32 slot = 19u;
    CheckI32("zc-fast map slot 19", MapSlot(slot, kSurfZcId), kD5500Ok);
    CheckU32("zc-fast no mapping at sel3", static_cast<UINT32>(g_fb.map_calls), 0u);

    abi::DecodeFrameOut dout;
    CheckI32("zc-fast frame0", SubmitFrameSlot(idr, static_cast<UINT32>(sizeof(idr)), 0u, 0x100u,
                                               slot, &dout), kD5500Ok);
    CheckU32("zc-fast f0 error", dout.error, 0u);
    CheckU32("zc-fast f0 displayBufferId", dout.displayBufferId, slot);
    CheckU32("zc-fast f0 primary slot", reinterpret_cast<const UINT16 *>(dout.reserved_008)[0],
             slot);
    CheckU32("zc-fast f0 mapped once", static_cast<UINT32>(g_fb.map_calls), 1u);
    CheckU32("zc-fast f0 map coded w", g_fb.map_coded_w, 320u);
    CheckU32("zc-fast f0 map coded h", g_fb.map_coded_h, 240u);
    CheckU32("zc-fast f0 ext decode", static_cast<UINT32>(g_fb.ext_decode_calls), 1u);
    CheckU32("zc-fast f0 ext iova", g_fb.last_ext_iova, g_fb.map_iova);
    CheckU32("zc-fast f0 ext size", g_fb.last_ext_size, g_fb.map_bytes);
    /* 这条就是"零拷贝"本身：经典后端一次都没被调用，也没有内部 OPB 需要归还。 */
    CheckU32("zc-fast f0 decode_frame calls", static_cast<UINT32>(g_fb.decode_calls), 0u);
    CheckU32("zc-fast f0 release_frame calls", static_cast<UINT32>(g_fb.release_calls), 0u);
    CheckU32("zc-fast f0 cache_clean (record mirror only)",
             static_cast<UINT32>(g_fb.cache_clean_calls), 1u);
    CheckU32("zc-fast f0 frames", g_sess.frames_decoded(), 1u);
    CheckU32("zc-fast f0 record writes", g_sess.record_writes(), 1u);
    CheckU32("zc-fast f0 notify", static_cast<UINT32>(g_fb.notify_calls), 1u);
    CheckU32("zc-fast f0 notify status", static_cast<UINT32>(g_fb.n_status), 0u);
    CheckU32("zc-fast f0 clock samples", g_clock_calls, 5u);
    const D5500PerfSnapshot &p0 = g_sess.perf();
    CheckU32("zc-fast f0 perf frames", p0.frames, 1u);
    CheckU32("zc-fast f0 copy is 0 us", p0.last_copy_us, 0u);
    CheckU32("zc-fast f0 annexb us", p0.last_annexb_us, 1000u);
    CheckU32("zc-fast f0 map count", p0.map_count, 1u);
    CheckU32("zc-fast f0 map us", p0.last_map_us, 4500u);
    CheckU32("zc-fast f0 map max", p0.map_us_max, 4500u);
    CheckU64("zc-fast f0 map sum", p0.map_us_sum, 4500ull);
    CheckU32("zc-fast f0 decode us", p0.last_decode_us, 1000u);
    CheckU32("zc-fast f0 dirty us", p0.last_dirty_us, 2000u);
    CheckU32("zc-fast f0 total us", p0.last_total_us, 8500u);
    CheckU32("zc-fast f0 perf callback", static_cast<UINT32>(g_fb.perf_calls), 1u);

    /* 帧 1：同一槽复用 —— 不再 map（仍为 1），ext 累计 2，仍然没有拷贝/归还。 */
    CheckI32("zc-fast frame1", SubmitFrameSlot(non_idr, static_cast<UINT32>(sizeof(non_idr)), 1u,
                                               0x200u, slot, &dout), kD5500Ok);
    CheckU32("zc-fast f1 error", dout.error, 0u);
    CheckU32("zc-fast f1 still mapped once", static_cast<UINT32>(g_fb.map_calls), 1u);
    CheckU32("zc-fast f1 ext decode total", static_cast<UINT32>(g_fb.ext_decode_calls), 2u);
    CheckU32("zc-fast f1 decode_frame still 0", static_cast<UINT32>(g_fb.decode_calls), 0u);
    CheckU32("zc-fast f1 release still 0", static_cast<UINT32>(g_fb.release_calls), 0u);
    CheckU32("zc-fast f1 frames", g_sess.frames_decoded(), 2u);
    CheckU32("zc-fast f1 copy sum stays 0", static_cast<UINT32>(p0.copy_us_sum), 0u);
    CheckU32("zc-fast f1 clock samples (no remap)", g_clock_calls, 9u);
    CheckU32("zc-fast f1 map count stays 1", p0.map_count, 1u);
    CheckU32("zc-fast f1 last map is 0 us", p0.last_map_us, 0u);
    CheckU32("zc-fast f1 decode us stays pure", p0.last_decode_us, 1000u);
    CheckU32("zc-fast f1 total us", p0.last_total_us, 4000u);
    CheckU32("zc-fast f1 perf callback", static_cast<UINT32>(g_fb.perf_calls), 2u);
    g_sess.Teardown();
    g_with_perf = 0;
}

/* J3. 不兼容表面（竖屏 bpr / 非页对齐 UV）→ 自动回退，且只试一次映射。 */
void TestZeroCopyIncompatibleFallback()
{
    static const UINT8 idr[] = { 0x65, 0x88, 0x84, 0x00, 0x10, 0x20, 0x30, 0x40 };
    static const UINT8 non_idr[] = { 0x41, 0x9A, 0x00, 0x11, 0x22 };
    const UINT32 avcc = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);

    g_zc_request = 1;
    CheckI32("zc-bad sel0",
             BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc, 4u, nullptr, 0u), kD5500Ok);
    /* 规划器拒绝这块表面（真机上就是竖屏 bpr=1088 对 stride=1152 这一类不兼容）：host 侧
     * 内核 thunk 不参与编译，所以用后端的失败返回表达同一件事 —— map_surface_iova 返回负值。 */
    g_fb.fail_map = 1;
    const UINT32 slot = 20u;
    CheckI32("zc-bad map slot 20", MapSlot(slot, kSurfPixAId), kD5500Ok);

    abi::DecodeFrameOut dout;
    CheckI32("zc-bad frame0", SubmitFrameSlot(idr, static_cast<UINT32>(sizeof(idr)), 0u, 0x100u,
                                              slot, &dout), kD5500Ok);
    CheckU32("zc-bad f0 error", dout.error, 0u);
    CheckU32("zc-bad f0 plan tried once", static_cast<UINT32>(g_fb.map_calls), 1u);
    CheckU32("zc-bad f0 no ext decode", static_cast<UINT32>(g_fb.ext_decode_calls), 0u);
    CheckU32("zc-bad f0 classic decode", static_cast<UINT32>(g_fb.decode_calls), 1u);
    CheckU32("zc-bad f0 release", static_cast<UINT32>(g_fb.release_calls), 1u);
    CheckU32("zc-bad f0 frames", g_sess.frames_decoded(), 1u);
    Check("zc-bad f0 pixels copied the classic way", g_pix_a[0] == g_nv12[0]);

    /* 同一槽下一帧：smmu_tried 已置位 ⇒ 不再反复重试映射。 */
    CheckI32("zc-bad frame1", SubmitFrameSlot(non_idr, static_cast<UINT32>(sizeof(non_idr)), 1u,
                                              0x200u, slot, &dout), kD5500Ok);
    CheckU32("zc-bad f1 no remap retry", static_cast<UINT32>(g_fb.map_calls), 1u);
    CheckU32("zc-bad f1 classic decode total", static_cast<UINT32>(g_fb.decode_calls), 2u);
    CheckU32("zc-bad f1 no unmap (nothing was mapped)", static_cast<UINT32>(g_fb.unmap_calls), 0u);
    CheckU32("zc-bad f1 frames", g_sess.frames_decoded(), 2u);
    g_sess.Teardown();
}

/* J4. SizeMismatch 动态回退：先解 SMMU 窗口，本帧无缝走 decode_frame + 拷贝。 */
void TestZeroCopySizeMismatchFallback()
{
    static const UINT8 idr[] = { 0x65, 0x88, 0x84, 0x00, 0x10, 0x20, 0x30, 0x40 };
    static const UINT8 non_idr[] = { 0x41, 0x9A, 0x00, 0x11, 0x22 };
    const UINT32 avcc = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);

    g_zc_request = 1;
    CheckI32("zc-mm sel0",
             BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc, 4u, nullptr, 0u), kD5500Ok);
    ConfigureZcPixelSurf();
    const UINT32 slot = 21u;
    CheckI32("zc-mm map slot 21", MapSlot(slot, kSurfZcId), kD5500Ok);

    /* 固件要的几何长到表面装不下：ext 解码返回 -48（kD5500ErrSizeMismatch）。 */
    g_fb.ext_rc = kD5500ErrSizeMismatch;
    abi::DecodeFrameOut dout;
    CheckI32("zc-mm frame0", SubmitFrameSlot(idr, static_cast<UINT32>(sizeof(idr)), 0u, 0x100u,
                                              slot, &dout), kD5500Ok);
    CheckU32("zc-mm f0 error", dout.error, 0u);
    CheckU32("zc-mm f0 mapped", static_cast<UINT32>(g_fb.map_calls), 1u);
    CheckU32("zc-mm f0 ext attempted", static_cast<UINT32>(g_fb.ext_decode_calls), 1u);
    /* 铁律在这一帧就生效：窗口先解，然后才回退拷贝。 */
    CheckU32("zc-mm f0 unmap immediately", static_cast<UINT32>(g_fb.unmap_calls), 1u);
    CheckU32("zc-mm f0 unmap iova", g_fb.last_unmap_iova, g_fb.map_iova);
    CheckU32("zc-mm f0 classic decode", static_cast<UINT32>(g_fb.decode_calls), 1u);
    CheckU32("zc-mm f0 release", static_cast<UINT32>(g_fb.release_calls), 1u);
    CheckU32("zc-mm f0 frames", g_sess.frames_decoded(), 1u);
    CheckU32("zc-mm f0 notify status", static_cast<UINT32>(g_fb.n_status), 0u);

    /* 下一帧：窗口已被清掉（smmu_tried 也清了），重新规划并成功走零拷贝。 */
    g_fb.ext_rc = 0;
    CheckI32("zc-mm frame1", SubmitFrameSlot(non_idr, static_cast<UINT32>(sizeof(non_idr)), 1u,
                                             0x200u, slot, &dout), kD5500Ok);
    CheckU32("zc-mm f1 error", dout.error, 0u);
    CheckU32("zc-mm f1 remapped", static_cast<UINT32>(g_fb.map_calls), 2u);
    CheckU32("zc-mm f1 ext total", static_cast<UINT32>(g_fb.ext_decode_calls), 2u);
    CheckU32("zc-mm f1 classic decode unchanged", static_cast<UINT32>(g_fb.decode_calls), 1u);
    CheckU32("zc-mm f1 frames", g_sess.frames_decoded(), 2u);
    g_sess.Teardown();
}

/* J5. 释放顺序铁律：三条路径上 unmap_surface_iova 严格早于 IOSurface 的 unmap/release。 */
void CheckReleaseOrder(const char *tag)
{
    const int iova = EvIndex(kEvUnmapIova, 0);
    const int mem = EvIndex(kEvUnmapMemDesc, 0);
    const int rel = EvIndex(kEvReleaseSurface, 0);
    char label[96];
    std::snprintf(label, sizeof(label), "%s: unmap_surface_iova recorded", tag);
    Check(label, iova >= 0);
    std::snprintf(label, sizeof(label), "%s: iova before unmap_mem_desc", tag);
    Check(label, iova >= 0 && mem > iova);
    std::snprintf(label, sizeof(label), "%s: iova before release_surface", tag);
    Check(label, iova >= 0 && rel > iova);
}

void TestZeroCopyReleaseOrder()
{
    static const UINT8 idr[] = { 0x65, 0x88, 0x84, 0x00, 0x10, 0x20, 0x30, 0x40 };
    const UINT32 avcc = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);

    g_zc_request = 1;
    CheckI32("zc-order sel0",
             BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc, 4u, nullptr, 0u), kD5500Ok);
    ConfigureZcPixelSurf();
    const UINT32 slot = 22u;
    abi::DecodeFrameOut dout;
    CheckI32("zc-order map", MapSlot(slot, kSurfZcId), kD5500Ok);
    CheckI32("zc-order frame0", SubmitFrameSlot(idr, static_cast<UINT32>(sizeof(idr)), 0u, 0x100u,
                                               slot, &dout), kD5500Ok);
    CheckU32("zc-order frame0 mapped", static_cast<UINT32>(g_fb.map_calls), 1u);
    CheckU32("zc-order frame0 ext", static_cast<UINT32>(g_fb.ext_decode_calls), 1u);

    /* (a) sel4 UnmapPixelBuffer：窗口必须先解。 */
    g_fs.event_count = 0;
    CheckI32("zc-order sel4 unmap", UnmapSlot(slot), kD5500Ok);
    CheckReleaseOrder("zc-order sel4");
    CheckU32("zc-order sel4 iova unmap count", static_cast<UINT32>(g_fb.unmap_calls), 1u);

    /* (b) 同槽换 surface_id：旧 surface 解映射之前先解窗口。 */
    CheckI32("zc-order remap zc", MapSlot(slot, kSurfZcId), kD5500Ok);
    CheckI32("zc-order frame1", SubmitFrameSlot(idr, static_cast<UINT32>(sizeof(idr)), 1u, 0x200u,
                                               slot, &dout), kD5500Ok);
    CheckU32("zc-order frame1 remapped", static_cast<UINT32>(g_fb.map_calls), 2u);
    g_fs.event_count = 0;
    CheckI32("zc-order slot swap", MapSlot(slot, kSurfPixAId), kD5500Ok);
    CheckReleaseOrder("zc-order slot swap");
    CheckU32("zc-order slot swap iova unmap count", static_cast<UINT32>(g_fb.unmap_calls), 2u);

    /* (c) DestroyDecodeDevice：UnmapAllPoolSlots 必经的先解窗口。 */
    CheckI32("zc-order swap back", MapSlot(slot, kSurfZcId), kD5500Ok);
    CheckI32("zc-order frame2", SubmitFrameSlot(idr, static_cast<UINT32>(sizeof(idr)), 2u, 0x300u,
                                               slot, &dout), kD5500Ok);
    CheckU32("zc-order frame2 mapped", static_cast<UINT32>(g_fb.map_calls), 3u);
    g_fs.event_count = 0;
    abi::DestroyDecodeDeviceIn din;
    abi::DestroyDecodeDeviceOut ddout;
    Zero(din);
    Zero(ddout);
    CheckI32("zc-order destroy",
             g_sess.HandleDestroyDecodeDevice(&din, sizeof(din), &ddout, sizeof(ddout)),
             kD5500Ok);
    /* v157：销毁时**不得**把映射过的池槽当主缓冲欠账上报。旧断言把 v156 实机崩溃
     * 的那个 bug（slot 128 → BufferPool::releaseBuffer(NULL, 0x80)）锁成了期望值。 */
    CheckU32("zc-order destroy primary count", static_cast<UINT32>(ddout.primaryBufferCount), 0u);
    CheckU32("zc-order destroy secondary count",
             static_cast<UINT32>(ddout.secondaryBufferCount), 0u);
    CheckU32("zc-order destroy never lists mapped slot",
             static_cast<UINT32>(ddout.primarySlots[0]), 0u);
    CheckReleaseOrder("zc-order destroy");
    CheckU32("zc-order destroy iova unmap count", static_cast<UINT32>(g_fb.unmap_calls), 3u);
    g_sess.Teardown();
}

/* v157 回归（v156 实机 videocodecd / mediaplaybackd 两次 EXC_BAD_ACCESS at 0x70）：
 * 建会话 → 只注册码流环槽 0x80（sel0 的 AppleD5500InitializeDecoder 干的事）→
 * **一帧都不解** → 销毁。真 AppleD5500.kext 的 sel1 primarySlots[] 只列 sel2 出帧
 * 消费掉却欠归还的宿主 BufferPool 索引，欠账集合为空；若把 pool_[] 里所有 valid 槽
 * （含 0x80）都上报，宿主的 H264H8.videodecoder 池（decoder+0x830）此时还是 NULL，
 * BufferPool::releaseBuffer(NULL, 0x80) 会在 `ldrb w8,[x0,#0x70]` 处当场段错误。
 * 本用例把“0 帧 + 0x80 已映射 ⇒ 主/副缓冲数仍为 0，且 0x80 确实被解映射”钉死。 */
void TestDestroyZeroFramesWithBitstreamSlot0x80()
{
    const UINT32 avcc = BuildAvcC(g_ring, Spec(320u, 240u), nullptr);
    CheckI32("v157 sel0",
             BootAndCreate(0x110000u, 320u, 240u, 2u, 4u, avcc, 4u, nullptr, 0u), kD5500Ok);

    CheckI32("v157 map bitstream slot 0x80",
             MapSlot(abi::kBitstreamSlot, kSurfRingId), kD5500Ok);
    Check("v157 bitstream slot mapped", g_sess.pool_slot_mapped(abi::kBitstreamSlot));
    CheckU32("v157 active pool count", g_sess.active_pool_count(), 1u);
    CheckU32("v157 frames decoded", static_cast<UINT32>(g_sess.frames_decoded()), 0u);

    abi::DestroyDecodeDeviceIn din;
    abi::DestroyDecodeDeviceOut dout;
    Zero(din);
    Zero(dout);
    CheckI32("v157 destroy zero frames",
             g_sess.HandleDestroyDecodeDevice(&din, sizeof(din), &dout, sizeof(dout)), kD5500Ok);
    CheckU32("v157 destroy primary count", dout.primaryBufferCount, 0u);
    CheckU32("v157 destroy secondary count", dout.secondaryBufferCount, 0u);
    for (UINT32 i = 0u; i < 32u; ++i) {
        Check("v157 primarySlots never lists bitstream slot",
              dout.primarySlots[i] != static_cast<UINT16>(abi::kBitstreamSlot));
    }
    Check("v157 bitstream slot unmapped", !g_sess.pool_slot_mapped(abi::kBitstreamSlot));
    CheckU32("v157 active pool count after destroy", g_sess.active_pool_count(), 0u);
    g_sess.Teardown();
}

int main()
{
    TestAbiAndRingSize();
    TestStateMachine();
    TestStateErrorsForPool();
    TestDecodeEndToEnd();
    TestRingWrap();
    TestRingSizeFallback();
    TestRingSizeAdoption();
    TestHevcCreate();
    TestScratchFallback();
    TestV140CodecMatrix();
    TestSpsFillH264();
    TestSpsFillHevc();
    TestSpsRejectHevcMain10();
    TestSpsRejectH264Chroma422Interlaced();
    TestMonoThenL008Surface();
    TestUnsupportedSurfaceFormatX420();
    TestRing63RecordSlots();
    TestPerfTraceBreakdown();
    /* v152: zero-copy NV12 end-to-end wiring. */
    TestZeroCopyCodedHevcOpen();
    TestZeroCopyFastPathAndReuse();
    TestZeroCopyIncompatibleFallback();
    TestZeroCopySizeMismatchFallback();
    TestZeroCopyReleaseOrder();
    /* v157: 0 帧 + 码流环槽 0x80 的销毁契约（v156 实机段错误）。 */
    TestDestroyZeroFramesWithBitstreamSlot0x80();

    if (g_fails != 0) {
        std::printf("test_apple_d5500: %d checks, %d FAILED\n", g_checks, g_fails);
        return 1;
    }
    std::printf("test_apple_d5500: ok (%d checks)\n", g_checks);
    return 0;
}

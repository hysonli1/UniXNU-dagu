/* DaguVideoSurface.cpp —— IOSurface 桥接层实现（M2 Wave 1）
 *
 * 编译形态：
 *   host 测试：`-DDAGU_VIDEO_HOST_TEST` ⇒ 只编纯核心（无任何 <IOKit/...>），
 *              tests/test_video_surface.cpp 直接 #include 本文件。
 *   内核构建：dagu-media-video.py 把本文件编进 libDaguVideo.a（需先把
 *              `services/DaguVideoSurface.cpp` 加进 SOURCES），此时编核心 + 核内适配器。
 *
 * 零静态构造器：本文件所有命名空间作用域对象都是零初始化 POD（函数指针表、
 * 指针、BOOL、常量表），不出现需要动态初始化的对象。
 */

/* IOKit 必须先于 types.h：与 package/Display/DaguDisplayGlue.cpp 的既有顺序一致
 * （那个 TU 是这套组合在 dagu 内核构建里已被证明可编译的先例）。 */
#if !defined(DAGU_VIDEO_HOST_TEST)
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSObject.h>
#include <mach/vm_param.h>
/* v153：与 Adreno650/services/bo/A650BoArena.cpp:43-44 逐字同型的 pmap 核内查询入口
 * （osfmk/vm/pmap.h:355 `unsigned int pmap_cache_attributes(ppnum_t pn)`，
 * boolean_t ≡ int，ppnum_t ≡ unsigned int）。已在同一 kernel.macho 实证链接成功。 */
extern "C" int pmap_valid_address(uint64_t physical);
extern "C" unsigned int pmap_cache_attributes(unsigned int pn);
#endif

#include "DaguVideoSurface.h"

/* v148：像素行拷贝改走 memcpy。本 TU 仍是 freestanding 双端可编（内核侧
 * <string.h> 就是 libkern 的 memcpy/memset），依然不引入任何 STL/异常/RTTI。 */
#include <string.h>

namespace dagu_video {

/* ================================================================== *
 * 0. 小工具（<string.h> 在 freestanding 白名单内，双端可用）
 * ================================================================== */
namespace {

inline VOID ZeroBytes(VOID *p, UINTN n)
{
    UINT8 *b = static_cast<UINT8 *>(p);
    for (UINTN i = 0; i < n; ++i) {
        b[i] = 0u;
    }
}

/* v148：4K 硬解实测 copy=35.4~60.9ms（占帧总耗时 75%），根因就是这里的逐字节
 * for —— 每行 3840 字节被拆成 3840 次 load/store。改成 memcpy 后编译器/内核
 * 可以直接用 NEON/LDP-STP 宽搬。n == 0 时 memcpy 的指针合法性是 UB，必须跳过；
 * 非空且 n > 0 才落库。 */
inline VOID CopyBytes(UINT8 *dst, const UINT8 *src, UINT32 n)
{
    if (n > 0u) {
        memcpy(dst, src, static_cast<size_t>(n));
    }
}

/* v152：NV12_128 几何全部按 2 的幂对齐（128 / 32 / 16 / 4096），所以用位运算即可。
 * 入参为 0 或对齐到 0 时返回 0，调用方（PlanZeroCopyNv12_128）自己有 >= 96 的下限。 */
inline UINT32 AlignUpU32(UINT32 v, UINT32 a)
{
    return (v + (a - 1u)) & ~(a - 1u);
}

inline UINT64 AlignUpU64(UINT64 v, UINT64 a)
{
    return (v + (a - 1u)) & ~(a - 1u);
}

/* SMMU / PA 表只接受真实的、4 KB 对齐的物理页。0 是"没有这段物理内存"的哨兵。 */
inline BOOL PaIsUsable(UINT64 pa)
{
    return (pa != 0u) && ((pa & 0xFFFu) == 0u);
}

}  /* namespace */

BOOL VerifyPrologueBytes(const UINT8 *actual, const UINT8 expected[kSurfacePrologueBytes])
{
    if (actual == nullptr || expected == nullptr) {
        return false;
    }
    for (UINT32 i = 0; i < kSurfacePrologueBytes; ++i) {
        if (actual[i] != expected[i]) {
            return false;
        }
    }
    return true;
}

VOID ZeroMappedSurface(MappedSurface *s)
{
    if (s == nullptr) {
        return;
    }
    ZeroBytes(s, sizeof(*s));
}

/* ================================================================== *
 * 1. SurfaceBridge
 * ================================================================== */
INT32 SurfaceBridge::Init(const SurfaceOps *ops)
{
    if (ops == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    if (ops->lookup_surface == nullptr || ops->release_surface == nullptr ||
        ops->device_lock == nullptr || ops->device_unlock == nullptr ||
        ops->get_mem_desc == nullptr || ops->map_mem_desc == nullptr ||
        ops->unmap_mem_desc == nullptr || ops->query_geometry == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    ops_ = ops;
    inited_ = true;
    return kSurfaceOk;
}

INT32 SurfaceBridge::MapById(UINT32 surface_id, VOID *task, MappedSurface *out)
{
    if (!inited_ || ops_ == nullptr || out == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    ZeroMappedSurface(out);

    VOID *surface = ops_->lookup_surface(ops_->ctx, surface_id, task);
    if (surface == nullptr) {
        return kSurfaceErrLookup;
    }
    if (ops_->device_lock(ops_->ctx, surface, 0u) != 0) {
        ops_->release_surface(ops_->ctx, surface);
        return kSurfaceErrLock;
    }

    /* 从这里开始，任何失败都必须 unlock + release。 */
    VOID *desc = ops_->get_mem_desc(ops_->ctx, surface);
    if (desc == nullptr) {
        (VOID)ops_->device_unlock(ops_->ctx, surface, 0u);
        ops_->release_surface(ops_->ctx, surface);
        return kSurfaceErrNoMemDesc;
    }

    VOID  *map = nullptr;
    UINT8 *va = nullptr;
    UINT32 size = 0u;
    const INT32 map_rc = ops_->map_mem_desc(ops_->ctx, desc, &map, &va, &size);
    if (map_rc != kSurfaceOk || map == nullptr || va == nullptr || size == 0u) {
        if (map != nullptr) {
            ops_->unmap_mem_desc(ops_->ctx, map, desc);
        }
        (VOID)ops_->device_unlock(ops_->ctx, surface, 0u);
        ops_->release_surface(ops_->ctx, surface);
        return kSurfaceErrMap;
    }

    /* 先把句柄写进 out，query_geometry 失败时才能按同一路径回退。 */
    out->surface = surface;
    out->mem_desc = desc;
    out->mem_map = map;
    out->va = va;
    out->size = size;
    out->surface_id = surface_id;

    if (ops_->query_geometry(ops_->ctx, surface, out) != kSurfaceOk) {
        ops_->unmap_mem_desc(ops_->ctx, map, desc);
        (VOID)ops_->device_unlock(ops_->ctx, surface, 0u);
        ops_->release_surface(ops_->ctx, surface);
        ZeroMappedSurface(out);
        return kSurfaceErrGeometry;
    }

    if (ops_->device_unlock(ops_->ctx, surface, 0u) != 0) {
        /* 解锁失败：锁状态未知，不再重试 unlock；只回退映射与引用。 */
        ops_->unmap_mem_desc(ops_->ctx, map, desc);
        ops_->release_surface(ops_->ctx, surface);
        ZeroMappedSurface(out);
        return kSurfaceErrLock;
    }

    out->valid = true;
    return kSurfaceOk;
}

INT32 SurfaceBridge::MarkDirty(MappedSurface *s)
{
    if (!inited_ || ops_ == nullptr || s == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    if (!s->valid || s->surface == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    if (ops_->device_lock(ops_->ctx, s->surface, 0u) != 0) {
        return kSurfaceErrLock;
    }
    if (ops_->device_unlock(ops_->ctx, s->surface, 0u) != 0) {
        return kSurfaceErrLock;
    }
    return kSurfaceOk;
}

VOID SurfaceBridge::Unmap(MappedSurface *s)
{
    if (s == nullptr) {
        return;
    }
    if (ops_ == nullptr) {
        /* 没有 ops 就没人能解映射；归零以免调用方把失效句柄当成有效。 */
        ZeroMappedSurface(s);
        return;
    }
    if (s->mem_map != nullptr || s->mem_desc != nullptr) {
        ops_->unmap_mem_desc(ops_->ctx, s->mem_map, s->mem_desc);
    }
    if (s->surface != nullptr) {
        ops_->release_surface(ops_->ctx, s->surface);
    }
    ZeroMappedSurface(s);
}

/* v152：IOMMU 侧的"这份 IOSurface 到底住哪几页物理内存"。
 * host mock 不实现 get_phys_pages 时返回 kSurfaceErrInvalidArg（= 该能力不可用），
 * 调用方（AppleD5500Core 的零拷贝分支）据此整帧回退 memcpy，不会崩也不会猜。 */
INT32 SurfaceBridge::ExtractPhysPages(const MappedSurface *s, UINT64 *out_pas, UINT32 cap_pages,
                                      UINT32 *out_count) const
{
    if (out_count != nullptr) {
        *out_count = 0u;
    }
    if (!inited_ || ops_ == nullptr || s == nullptr || out_pas == nullptr ||
        out_count == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    if (!s->valid || s->mem_desc == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    if (ops_->get_phys_pages == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    return ops_->get_phys_pages(ops_->ctx, s->mem_desc, out_pas, cap_pages, out_count);
}

/* v152：首次把 IOSurface 交给 IRIS2 DMA 前的 `dc civac + dsb sy`。
 * 没有安装回调（host / 老 ops 表）时是安全 no-op —— 这不是错误路径，
 * 只是"没有缓存维护能力"的构建形态。 */
VOID SurfaceBridge::InvalidateCleanRange(VOID *va, UINT32 len) const
{
    if (!inited_ || ops_ == nullptr || ops_->cache_inv_clean == nullptr || va == nullptr ||
        len == 0u) {
        return;
    }
    ops_->cache_inv_clean(ops_->ctx, va, len);
}

/* v153：fail-closed 非可缓存页判定。未装回调 / 参数非法一律按可缓存返回 false，
 * 绝不因为缺少探测能力而误跳 dc civac。 */
BOOL SurfaceBridge::PagesAreUncached(const UINT64 *pas, UINT32 count,
                                     UINT32 *out_sample_attr) const
{
    if (out_sample_attr != nullptr) {
        *out_sample_attr = 0u;
    }
    if (!inited_ || ops_ == nullptr || ops_->pages_uncached == nullptr ||
        pas == nullptr || count == 0u) {
        return false;
    }
    return ops_->pages_uncached(ops_->ctx, pas, count, out_sample_attr);
}

/* ================================================================== *
 * 2. NV12 线性拷贝
 * ================================================================== */
namespace {

/* plane p 的上界（相对 surface 基址的绝对偏移）。
 * alloc_size 未知（0）时退回整个映射长度；alloc_size 越过映射长度时**钳到**映射长度。
 * v142 实证：Apple 的 AppleD5500.kext 从不调用 G2（getAllocSizeOfPlane, 0x4b9ede4,
 * `[plane+0x28]`），所以 `plane[1].offset + plane[1].alloc_size > dst->size` 是**正常**
 * 几何（[plane+0x28] 可能页对齐、甚至等于整个分配大小），旧代码把它判成 0u 正是 iPadOS
 * 1080p 上 `rc=-9 kSurfaceErrBounds` 的直接原因。真正的权威上界是 dst->size
 * （IOMemoryMap::getLength），而像素范围仍由 RangeFits + "y_last/uv_last <= dst->size"
 * 逐字节卡死 —— 钳到 total 不会让任何一次写越过映射末尾。
 * 只有"plane 起点已经落在映射之外"才是真坏。 */
inline UINT64 PlaneLimit(const MappedSurface *s, UINT32 p)
{
    const UINT64 total = static_cast<UINT64>(s->size);
    if (p >= s->plane_count) {
        return total;
    }
    const UINT64 off = static_cast<UINT64>(s->planes[p].offset);
    if (off >= total) {
        return 0u;
    }
    const UINT64 alloc = static_cast<UINT64>(s->planes[p].alloc_size);
    if (alloc == 0u) {
        return total;
    }
    const UINT64 end = off + alloc;
    if (end < off || end > total) {
        return total;
    }
    return end;
}

/* plane 0 的上界：与 PlaneLimit 同纪律，但**不看 plane_count** —— 'L008' 在实机上
 * 报 plane_count == 0，却仍然带着 planes[0].offset/alloc_size（925696）。若直接复用
 * PlaneLimit()，它会因 `p >= plane_count` 提前返回整个映射长度，plane 0 的 alloc 钳位
 * 就被跳过了（"alloc 少一行"这种真越界会被漏判成成功）。alloc==0 或越过映射长度时
 * 退回整个映射长度，与 v142 的结论一致。 */
inline UINT64 PlaneZeroLimit(const MappedSurface *s)
{
    const UINT64 total = static_cast<UINT64>(s->size);
    const UINT64 off = static_cast<UINT64>(s->planes[0].offset);
    if (off >= total) {
        return 0u;
    }
    const UINT64 alloc = static_cast<UINT64>(s->planes[0].alloc_size);
    if (alloc == 0u) {
        return total;
    }
    const UINT64 end = off + alloc;
    if (end < off || end > total) {
        return total;
    }
    return end;
}

/* off + (rows-1)*bpr + row_bytes <= limit ?（rows == 0 视为空范围） */
inline BOOL RangeFits(UINT64 limit, UINT64 off, UINT64 bpr, UINT32 rows, UINT32 row_bytes,
                      UINT64 *out_last)
{
    if (rows == 0u) {
        *out_last = off;
        return true;
    }
    const UINT64 last = off + static_cast<UINT64>(rows - 1u) * bpr + static_cast<UINT64>(row_bytes);
    *out_last = last;
    return last <= limit;
}

#if defined(DAGU_VIDEO_HOST_TEST)

/* v142：拷贝失败只有一个出口。host 构建完全不产生日志 —— 对 KernelLog 零引用。 */
inline INT32 Nv12CopyFail(INT32 rc, const UINT8 *, UINT32, UINT32, UINT32, UINT32, UINT32,
                          const MappedSurface *)
{
    return rc;
}

#else

/* 核内构建：打一行诊断后原样返回 rc（定义在 §3 核内适配器的同一匿名 namespace 里）。
 * 声明放在这里是因为 CopyIris2Nv12ToSurface 两种构建形态都要编。 */
INT32 Nv12CopyFail(INT32 rc, const UINT8 *src_base, UINT32 src_size, UINT32 src_y_stride,
                   UINT32 src_y_scanlines, UINT32 width, UINT32 height,
                   const MappedSurface *dst);

#endif

}  /* namespace */

/* ------------------------------------------------------------------ *
 * 2a. 像素格式分派（v144）
 * ------------------------------------------------------------------ *
 * v143 实机（iPadOS 21H461 dagu）：'L008'（0x4C303038，单平面 8bit luma）被
 * 直接当成"plane_count < 2"的 packed NV12，走完整套 2-plane 检查后回一个笼统的
 * rc=-9（kSurfaceErrBounds）—— 日志里完全看不出"格式根本不支持"。这里把它收敛成
 * 一次 O(1) 的 `switch (pixel_format)`：分派结果只由本函数决定，消费者只按种类办事。
 *
 * 纯 switch（无循环、无字符串比较、无 STL、无静态构造器），常量时间。 */
SurfaceCopyKind ClassifySurfaceFormat(UINT32 pixel_format, UINT32 plane_count)
{
    switch (pixel_format) {
    case kPixelFmt420v:
    case kPixelFmt420f:
        /* 8bit 双平面 NV12：必须真有 Y + UV 两个 plane。plane_count < 2 说明 iOS 侧
         * 没给 UV 几何 —— 宁可拒（-10），也不猜一个 packed 布局出来。 */
        return (plane_count >= 2u) ? kSurfaceCopyNv12BiPlanar : kSurfaceCopyUnsupported;

    case kPixelFmtL008:
        /* 8bit 单平面 luma。实机 plane_count 是 0（planes[0] 仍带 offset/bpr），
         * 少数构建报 1；两者都按 luma-only 处理。plane_count >= 2 与"只有 Y"自相
         * 矛盾，判不支持。 */
        return (plane_count <= 1u) ? kSurfaceCopyLumaOnly8 : kSurfaceCopyUnsupported;

    case kPixelFmtX420:
    case kPixelFmtXf20:
        /* 10bit 双平面 P010：几何与 NV12 同构但每样本 2 字节。本版没有 16bit 行拷贝 +
         * range 转换路径，明确留给 M3（返回 kSurfaceErrUnsupportedFmt）。 */
        return (plane_count >= 2u) ? kSurfaceCopyP010BiPlanar : kSurfaceCopyUnsupported;

    case 0u:
        /* 旧版合成/mock 几何：v141/v142 的 host 用例（以及不填 pixel_format 的调用方）
         * 根本不设格式。plane_count >= 2 走标准 bi-planar，<= 1 走 packed 回退，两条
         * 都在 kSurfaceCopyNv12BiPlanar 分支内部（见 CopyIris2Nv12ToSurface）。
         * 真实 iPadOS surface 的 pixel_format 从不为 0，所以这只影响合成用例。 */
        return kSurfaceCopyNv12BiPlanar;

    default:
        /* 'BGRA'(0x42475241) / 'x422' / 任何没登记的格式：一律"不支持"，
         * 绝不悄悄回落到 NV12 去写错像素。 */
        return kSurfaceCopyUnsupported;
    }
}

INT32 CopyIris2Nv12ToSurface(const UINT8 *src_base, UINT32 src_size,
                             UINT32 src_y_stride, UINT32 src_y_scanlines,
                             UINT32 width, UINT32 height,
                             MappedSurface *dst,
                             SurfaceCacheCleanFn cache_clean, VOID *cache_ctx)
{
    if (dst == nullptr || src_base == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    if (!dst->valid || dst->va == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    if (width < 2u || height < 2u) {
        return kSurfaceErrInvalidArg;
    }
    if (((width | height) & 1u) != 0u) {
        return kSurfaceErrInvalidArg;   /* 奇数尺寸：NV12 半采样无从落行 */
    }
    if (src_y_stride < width || src_y_scanlines < height) {
        return kSurfaceErrInvalidArg;   /* 源几何自相矛盾 */
    }

    /* v139 回归：1D raw-byte surface（videocodecd 用 kIOSurfaceAllocSize 建的码流
     * ring：plane_count==0、顶层 w/h==0、plane0 bpr==0）不是像素目标，任何格式都写
     * 不了它 —— 必须在格式分派前就按**几何**拒绝（保持 -6，而不是变成 -10）。 */
    if (dst->planes[0].bytes_per_row == 0u && dst->width == 0u && dst->height == 0u) {
        return Nv12CopyFail(kSurfaceErrGeometry, src_base, src_size, src_y_stride,
                            src_y_scanlines, width, height, dst);
    }

    /* v144：O(1) 格式分派。NV12 之外的两个"真支持"分支（luma / 未来 P010）各自
     * 独立校验自己的几何，绝不共享 NV12 的 2-plane 假设。 */
    switch (ClassifySurfaceFormat(dst->pixel_format, dst->plane_count)) {
    case kSurfaceCopyNv12BiPlanar:
        break;   /* 走下面 v142 已实机验证的 Y + UV 双平面 / packed 路径 */

    case kSurfaceCopyLumaOnly8: {
        /* 'L008'：单平面 8bit luma。实机几何（21H461）：
         *   fmt=0x4c303038 pl=0 sz=925696 w=1280 h=720 p0=(off=0 bpr=1280 sz=925696)
         * 即 plane_count==0 却带着 offset/bpr，顶层 w/h 才是权威。所以平面几何优先
         * 用 planes[0]，其为 0 时回退 dst->width / dst->height（不能反过来）。 */
        const UINT32 luma_pw = (dst->planes[0].width != 0u) ? dst->planes[0].width
                                                            : dst->width;
        const UINT32 luma_ph = (dst->planes[0].height != 0u) ? dst->planes[0].height
                                                             : dst->height;
        const UINT64 luma_off = static_cast<UINT64>(dst->planes[0].offset);
        const UINT64 luma_bpr = static_cast<UINT64>(dst->planes[0].bytes_per_row);
        if (luma_pw == 0u || luma_ph == 0u || luma_bpr == 0u) {
            return Nv12CopyFail(kSurfaceErrGeometry, src_base, src_size, src_y_stride,
                                src_y_scanlines, width, height, dst);
        }

        /* 只拷可见的 luma 窗口（源是宏块补齐的 1088，目标是裁剪后的 1080）。 */
        const UINT32 luma_w = (width < luma_pw) ? width : luma_pw;
        const UINT32 luma_h = (height < luma_ph) ? height : luma_ph;
        if (luma_w < 2u || luma_h < 2u) {
            return Nv12CopyFail(kSurfaceErrGeometry, src_base, src_size, src_y_stride,
                                src_y_scanlines, width, height, dst);
        }
        if (luma_bpr < static_cast<UINT64>(luma_w)) {
            return Nv12CopyFail(kSurfaceErrGeometry, src_base, src_size, src_y_stride,
                                src_y_scanlines, width, height, dst);   /* 行装不下 luma_w */
        }

        /* 目标：只有 Y 一个范围。用 PlaneZeroLimit()：plane_count==0 时也要尊重
         * planes[0].alloc_size（实机 L008 就是 pl=0 + alloc=925696 的形状）。 */
        const UINT64 luma_limit = PlaneZeroLimit(dst);
        UINT64 luma_last = 0u;
        if (luma_limit == 0u ||
            !RangeFits(luma_limit, luma_off, luma_bpr, luma_h, luma_w, &luma_last) ||
            luma_last > static_cast<UINT64>(dst->size)) {
            return Nv12CopyFail(kSurfaceErrBounds, src_base, src_size, src_y_stride,
                                src_y_scanlines, width, height, dst);
        }

        /* 源：只读 Y 行 —— 不碰 base + stride*scanlines 之后的 UV 区，也不要求它存在。
         * 精确需求 = (luma_h-1) 个整 stride + 最后一行的 luma_w 字节。 */
        const UINT64 luma_src_need =
            static_cast<UINT64>(src_y_stride) * static_cast<UINT64>(luma_h - 1u) +
            static_cast<UINT64>(luma_w);
        if (luma_src_need > static_cast<UINT64>(src_size)) {
            return Nv12CopyFail(kSurfaceErrBounds, src_base, src_size, src_y_stride,
                                src_y_scanlines, width, height, dst);
        }

        for (UINT32 r = 0; r < luma_h; ++r) {
            CopyBytes(dst->va + luma_off + static_cast<UINT64>(r) * luma_bpr,
                      src_base + static_cast<UINT64>(r) * static_cast<UINT64>(src_y_stride),
                      luma_w);
        }

        /* cache：只清真正写过的 luma 字节（一次，不是 Y+UV 两次）。 */
        if (cache_clean != nullptr) {
            const UINT64 luma_len =
                static_cast<UINT64>(luma_h - 1u) * luma_bpr + static_cast<UINT64>(luma_w);
            cache_clean(cache_ctx, dst->va + luma_off, static_cast<UINT32>(luma_len));
        }
        return kSurfaceOk;
    }

    /* M3 槽位：'x420'/'xf20' 是 10bit 双平面 P010（每样本 2 字节）。本版没有 16bit
     * 行拷贝 + range 转换，明确报"格式不支持"，不做半对半错的 8bit 近似。 */
    case kSurfaceCopyP010BiPlanar:
    case kSurfaceCopyUnsupported:
    default:
        return Nv12CopyFail(kSurfaceErrUnsupportedFmt, src_base, src_size, src_y_stride,
                            src_y_scanlines, width, height, dst);
    }

    /* v142：解码器给的高度可能是宏块补齐值（1920x1088），而目标 IOSurface 是裁剪后的
     * 1920x1080。以 dst 的 plane 0 几何为上界裁剪**拷贝窗口**（只拷可见的偶数行列）；
     * 源侧的 stride/scanlines 是 IRIS2 的 512 对齐值，保持不动。 */
    UINT32 copy_w = width;
    UINT32 copy_h = height;
    if (dst->planes[0].width > 0u && copy_w > dst->planes[0].width) {
        copy_w = dst->planes[0].width & ~1u;
    }
    if (dst->planes[0].height > 0u && copy_h > dst->planes[0].height) {
        copy_h = dst->planes[0].height & ~1u;
    }
    if (copy_w < 2u || copy_h < 2u) {
        return Nv12CopyFail(kSurfaceErrGeometry, src_base, src_size, src_y_stride,
                            src_y_scanlines, width, height, dst);
    }

    const UINT32 uv_rows = copy_h >> 1u;

    UINT64 y_off;
    UINT64 y_bpr;
    UINT64 uv_off;
    UINT64 uv_bpr;
    UINT64 y_limit;
    UINT64 uv_limit;

    if (dst->plane_count >= 2u) {
        y_off = static_cast<UINT64>(dst->planes[0].offset);
        y_bpr = static_cast<UINT64>(dst->planes[0].bytes_per_row);
        uv_off = static_cast<UINT64>(dst->planes[1].offset);
        uv_bpr = static_cast<UINT64>(dst->planes[1].bytes_per_row);
        y_limit = PlaneLimit(dst, 0u);
        uv_limit = PlaneLimit(dst, 1u);
        if (y_limit == 0u || uv_limit == 0u) {
            return Nv12CopyFail(kSurfaceErrBounds, src_base, src_size, src_y_stride,
                                src_y_scanlines, width, height, dst);
        }
    } else {
        /* packed NV12：Y 紧接 UV；UV 起点用 surface 的 plane 0 高度（未知时退回拷贝高度） */
        y_off = static_cast<UINT64>(dst->planes[0].offset);
        y_bpr = static_cast<UINT64>(dst->planes[0].bytes_per_row);
        const UINT64 packed_rows = (dst->planes[0].height != 0u)
                                       ? static_cast<UINT64>(dst->planes[0].height)
                                       : static_cast<UINT64>(copy_h);
        uv_off = y_bpr * packed_rows;
        uv_bpr = y_bpr;
        y_limit = static_cast<UINT64>(dst->size);
        uv_limit = static_cast<UINT64>(dst->size);
        if (dst->planes[0].alloc_size != 0u) {
            const UINT64 end = y_off + static_cast<UINT64>(dst->planes[0].alloc_size);
            if (end < y_off) {
                return Nv12CopyFail(kSurfaceErrBounds, src_base, src_size, src_y_stride,
                                    src_y_scanlines, width, height, dst);
            }
            if (end < y_limit) {
                y_limit = end;
            }
        }
    }

    if (y_bpr == 0u || uv_bpr == 0u) {
        return Nv12CopyFail(kSurfaceErrGeometry, src_base, src_size, src_y_stride,
                            src_y_scanlines, width, height, dst);
    }
    if (y_bpr < static_cast<UINT64>(copy_w) || uv_bpr < static_cast<UINT64>(copy_w)) {
        return Nv12CopyFail(kSurfaceErrGeometry, src_base, src_size, src_y_stride,
                            src_y_scanlines, width, height, dst);   /* 行装不下 copy_w 字节 */
    }

    UINT64 y_last = 0u;
    UINT64 uv_last = 0u;
    if (!RangeFits(y_limit, y_off, y_bpr, copy_h, copy_w, &y_last) || y_last > y_limit) {
        return Nv12CopyFail(kSurfaceErrBounds, src_base, src_size, src_y_stride,
                            src_y_scanlines, width, height, dst);
    }
    if (!RangeFits(uv_limit, uv_off, uv_bpr, uv_rows, copy_w, &uv_last) || uv_last > uv_limit) {
        return Nv12CopyFail(kSurfaceErrBounds, src_base, src_size, src_y_stride,
                            src_y_scanlines, width, height, dst);
    }
    if (y_last > static_cast<UINT64>(dst->size) || uv_last > static_cast<UINT64>(dst->size)) {
        return Nv12CopyFail(kSurfaceErrBounds, src_base, src_size, src_y_stride,
                            src_y_scanlines, width, height, dst);
    }

    /* 源：Y 在 base+0，UV 在 base + y_stride*y_scanlines（两者 stride 相同）。
     * 只按真正要拷的行数列数算源需求：补齐出来的行根本不需要读。 */
    const UINT64 src_y_bytes =
        static_cast<UINT64>(src_y_stride) * static_cast<UINT64>(src_y_scanlines);
    const UINT64 src_need = src_y_bytes +
                            static_cast<UINT64>(uv_rows - 1u) * static_cast<UINT64>(src_y_stride) +
                            static_cast<UINT64>(copy_w);
    if (src_need > static_cast<UINT64>(src_size)) {
        return Nv12CopyFail(kSurfaceErrBounds, src_base, src_size, src_y_stride,
                            src_y_scanlines, width, height, dst);
    }

    /* 逐行拷贝：IRIS2 的 512 对齐 stride → surface 的小 bpr，不能整段 memcpy。 */
    for (UINT32 r = 0; r < copy_h; ++r) {
        CopyBytes(dst->va + y_off + static_cast<UINT64>(r) * y_bpr,
                  src_base + static_cast<UINT64>(r) * static_cast<UINT64>(src_y_stride),
                  copy_w);
    }
    for (UINT32 r = 0; r < uv_rows; ++r) {
        CopyBytes(dst->va + uv_off + static_cast<UINT64>(r) * uv_bpr,
                  src_base + src_y_bytes +
                      static_cast<UINT64>(r) * static_cast<UINT64>(src_y_stride),
                  copy_w);
    }

    /* cache：只清真正写过的字节（(rows-1)*bpr + width），顺序 Y → UV。 */
    if (cache_clean != nullptr) {
        const UINT64 y_len =
            static_cast<UINT64>(copy_h - 1u) * y_bpr + static_cast<UINT64>(copy_w);
        const UINT64 uv_len =
            static_cast<UINT64>(uv_rows - 1u) * uv_bpr + static_cast<UINT64>(copy_w);
        cache_clean(cache_ctx, dst->va + y_off, static_cast<UINT32>(y_len));
        cache_clean(cache_ctx, dst->va + uv_off, static_cast<UINT32>(uv_len));
    }

    return kSurfaceOk;
}

/* ================================================================== *
 * 2b. geometry 真值判定（纯核心，host 可测）
 * ================================================================== */
/* v139 实证：videocodecd 的码流 ring 是 `kIOSurfaceAllocSize` 建的 **1D raw-byte**
 * IOSurface —— IOSurfaceGetPlaneCount()==0、width==height==bytesPerRow==0，只有
 * allocSize（0x310000）有意义。v138 的严格 2D 检查把它当坏几何拒掉，导致
 * sel0(CreateDecodeDevice) 返回 kSurfaceErrGeometry(-6)。故：
 *   size == 0                -> 拒（没有可映射的字节，任何消费者都用不了）；
 *   planeCount==0 && w==h==0 && bpr==0 && size>0 -> 放行（1D raw ring）；
 *   其余仍走严格 2D（w/h/bpr 全非 0，2 plane 时 uv bpr 也非 0）。
 * 放行 1D 不会让像素路径拿到半残几何：2D 消费者（CopyIris2Nv12ToSurface）自己
 * 仍按 `bpr >= width` 判，1D 几何在那里照样返回 kSurfaceErrGeometry。
 * 注：部分 iOS 版本把这种 surface 报成 w=allocSize / h=1 / bpr=allocSize，
 * 那种形状本来就过 2D 检查，无需特判。 */
BOOL SurfaceGeometryUsable(const MappedSurface *out)
{
    if (out == nullptr || out->size == 0u) {
        return false;
    }
    const BOOL is_raw_1d = (out->plane_count == 0u && out->width == 0u && out->height == 0u &&
                            out->planes[0].bytes_per_row == 0u);
    if (is_raw_1d) {
        return true;
    }
    if (out->width == 0u || out->height == 0u || out->planes[0].bytes_per_row == 0u) {
        return false;
    }
    if (out->plane_count >= 2u && out->planes[1].bytes_per_row == 0u) {
        return false;
    }
    return true;
}

/* ================================================================== *
 * 2c. v152：零拷贝几何规划 + PA 页表拼装（纯 freestanding，host 全可测）
 * ================================================================== *
 * 为什么需要"黑洞页"：IRIS2 的 NV12_128 布局是把 Y 和 UV 两段按
 * `stride * scanlines` 顺序摆在一段**连续**的 IOVA 窗口里，而 IOSurface 的
 * Y/UV 两段在页表里通常不是首尾相接（中间还夹着 surface 头部/对齐 padding）。
 * 把 IOSurface 的物理页直接散映射进 SMMU 时，两段之间的缺口就只能填一个
 * **复用的哑页**：IRIS2 往里面写的字节永远不被读，只要页是真实可写且 4 KB 对齐。
 * 于是"整段物理连续 12 MB"变成"3060 个任意 PA + 1 个哑页"，4K 也能零拷贝。 */

BOOL PlanZeroCopyNv12_128(const MappedSurface &dst, UINT32 coded_w, UINT32 coded_h,
                          ZeroCopyPlan *out)
{
    if (out == nullptr) {
        return false;
    }
    ZeroBytes(out, sizeof(*out));

    /* 红线 1：只接受真正 2-plane 的 8bit NV12。'L008'（单平面 luma）/'x420'/'xf20'
     * （10bit P010）以及 pixel_format == 0 的合成几何都不在零拷贝白名单里 ——
     * 零拷贝的代价是"写错一个字节就花屏且没有第二次机会"，宁可不做。 */
    if (!dst.valid || dst.plane_count < 2u) {
        return false;
    }
    if (dst.pixel_format != kPixelFmt420v && dst.pixel_format != kPixelFmt420f) {
        return false;
    }
    if (ClassifySurfaceFormat(dst.pixel_format, dst.plane_count) != kSurfaceCopyNv12BiPlanar) {
        return false;
    }

    /* 红线 2：NV12_128 几何。常数见 msm_media_info.h:100-107（COLOR_FMT_NV12_128）：
     *   Y  stride = ALIGN(w, 128)，Y  scanlines = ALIGN(h, 32)，
     *   UV scanlines = ALIGN(ALIGN(h, 2) / 2, 16) = ALIGN((h + 1) / 2, 16)。 */
    if (coded_w < kZeroCopyMinDim || coded_h < kZeroCopyMinDim) {
        return false;
    }
    const UINT32 y_stride = AlignUpU32(coded_w, kZeroCopyNv12StrideAlign);
    const UINT32 y_scan = AlignUpU32(coded_h, kZeroCopyNv12YScanAlign);
    const UINT32 uv_rows = (coded_h + 1u) >> 1u;
    const UINT32 uv_scan = AlignUpU32(uv_rows, kZeroCopyNv12UvScanAlign);
    if (y_stride < coded_w || y_scan < coded_h || uv_scan < uv_rows) {
        return false;   /* 对齐加法溢出（coded_w/h 接近 UINT32_MAX） */
    }

    const UINT64 iris_y_bytes = static_cast<UINT64>(y_stride) * static_cast<UINT64>(y_scan);
    const UINT64 iris_uv_bytes = static_cast<UINT64>(y_stride) * static_cast<UINT64>(uv_scan);
    const UINT64 iris_total = iris_y_bytes + iris_uv_bytes;
    if (iris_y_bytes > 0xFFFFFFFFULL || iris_uv_bytes > 0xFFFFFFFFULL ||
        iris_total > 0xFFFFFFFFULL) {
        return false;   /* ZeroCopyPlan 的字段是 UINT32，装不下就不规划 */
    }

    const SurfacePlaneInfo &p0 = dst.planes[0];
    const SurfacePlaneInfo &p1 = dst.planes[1];

    /* 红线 3：行距必须**精确**等于 NV12_128 的 stride。竖屏 1080x1920 的
     * bpr=1088 对 stride=1152 在这里自动回退 memcpy（差 64 字节，逐行都会错位）。 */
    if (p0.bytes_per_row != y_stride || p1.bytes_per_row != y_stride) {
        return false;
    }

    /* 红线 4：两个 plane 的起点都必须页对齐（PA 表按 4 KB 页拼装，半个页拼不出来），
     * UV 必须在 Y 之后，且 UV 起点要落在映射长度之内。 */
    if ((p0.offset & 0xFFFu) != 0u || (p1.offset & 0xFFFu) != 0u) {
        return false;
    }
    if (p1.offset <= p0.offset || dst.size <= p1.offset) {
        return false;
    }

    /* 红线 5：Y 段页拼接。y_span 必须装得下可见 Y 行（coded_h * stride）、不能超过
     * NV12_128 的 Y 段，且与 Y 段之间的差额必须是整页（否则哑页会错位半页）。 */
    const UINT64 y_span = static_cast<UINT64>(p1.offset) - static_cast<UINT64>(p0.offset);
    if (y_span < static_cast<UINT64>(coded_h) * static_cast<UINT64>(y_stride)) {
        return false;
    }
    if (y_span > iris_y_bytes) {
        return false;
    }
    if (((iris_y_bytes - y_span) & 0xFFFu) != 0u) {
        return false;
    }
    const UINT32 y_start = p0.offset / kZeroCopyPageBytes;
    const UINT32 y_real = static_cast<UINT32>(y_span / kZeroCopyPageBytes);
    const UINT32 y_dummy = static_cast<UINT32>((iris_y_bytes - y_span) / kZeroCopyPageBytes);

    /* 红线 6：UV 段页拼接。可见 UV 行必须真的落在映射里；真 UV 页不够时用哑页
     * 补齐（IRIS2 允许写超出可见区，读的时候只看可见行）。 */
    const UINT32 surf_total = static_cast<UINT32>(AlignUpU64(dst.size, kZeroCopyPageBytes) /
                                                  kZeroCopyPageBytes);
    const UINT64 vis_uv_bytes = static_cast<UINT64>(uv_rows) * static_cast<UINT64>(y_stride);
    if (static_cast<UINT64>(dst.size) - static_cast<UINT64>(p1.offset) < vis_uv_bytes) {
        return false;
    }
    const UINT32 uv_start = p1.offset / kZeroCopyPageBytes;
    if (uv_start >= surf_total) {
        return false;   /* 红线 4 已保证不成立，这里防御性兜底（避免无符号下溢） */
    }
    const UINT32 surf_uv_pages = surf_total - uv_start;
    const UINT32 need_uv = static_cast<UINT32>(AlignUpU64(iris_uv_bytes, kZeroCopyPageBytes) /
                                               kZeroCopyPageBytes);
    const UINT32 uv_real = (surf_uv_pages < need_uv) ? surf_uv_pages : need_uv;
    const UINT32 uv_dummy = need_uv - uv_real;

    if (static_cast<UINT64>(y_start) + y_real > surf_total ||
        static_cast<UINT64>(uv_start) + uv_real > surf_total) {
        return false;
    }
    const UINT32 total = y_real + y_dummy + uv_real + uv_dummy;
    if (static_cast<UINT64>(total) * kZeroCopyPageBytes < iris_total) {
        return false;
    }

    out->eligible = true;
    out->iris_stride = y_stride;
    out->iris_y_scanlines = y_scan;
    out->iris_uv_scanlines = uv_scan;
    out->iris_total_bytes = static_cast<UINT32>(AlignUpU64(iris_total, kZeroCopyPageBytes));
    out->y_start_page = y_start;
    out->y_real_pages = y_real;
    out->y_dummy_pages = y_dummy;
    out->uv_start_page = uv_start;
    out->uv_real_pages = uv_real;
    out->uv_dummy_pages = uv_dummy;
    out->total_pages = total;
    return true;
}

INT32 BuildZeroCopyPaTable(const ZeroCopyPlan &plan, const UINT64 *surf_pas,
                           UINT32 surf_page_count, UINT64 dummy_pa, UINT64 *out_pas,
                           UINT32 out_cap, UINT32 *out_count)
{
    if (out_count != nullptr) {
        *out_count = 0u;
    }
    if (out_pas == nullptr || out_count == nullptr || surf_pas == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    if (!plan.eligible || plan.total_pages == 0u) {
        return kSurfaceErrInvalidArg;
    }
    /* 哑页是 IRIS2 唯一会写、但永远不被读的页 —— 它必须是真实可写的物理页。 */
    if (!PaIsUsable(dummy_pa)) {
        return kSurfaceErrInvalidArg;
    }
    /* 规划自洽性：total_pages 必须等于四段之和（防御"手搓 plan"绕过规划器）。 */
    if (plan.total_pages != plan.y_real_pages + plan.y_dummy_pages + plan.uv_real_pages +
                                plan.uv_dummy_pages) {
        return kSurfaceErrInvalidArg;
    }
    if (out_cap < plan.total_pages) {
        return kSurfaceErrInvalidArg;
    }
    if (static_cast<UINT64>(plan.y_start_page) + plan.y_real_pages > surf_page_count ||
        static_cast<UINT64>(plan.uv_start_page) + plan.uv_real_pages > surf_page_count) {
        return kSurfaceErrBounds;
    }

    /* 先全量校验被引用的真页，再落表：失败时 out_pas 一个字节都不写，
     * 调用方永远拿不到"半张表"（半张表喂 FTB = 直接 DMA 到野物理页）。 */
    for (UINT32 i = 0; i < plan.y_real_pages; ++i) {
        if (!PaIsUsable(surf_pas[plan.y_start_page + i])) {
            return kSurfaceErrInvalidArg;
        }
    }
    for (UINT32 i = 0; i < plan.uv_real_pages; ++i) {
        if (!PaIsUsable(surf_pas[plan.uv_start_page + i])) {
            return kSurfaceErrInvalidArg;
        }
    }

    UINT32 n = 0u;
    for (UINT32 i = 0; i < plan.y_real_pages; ++i) {
        out_pas[n++] = surf_pas[plan.y_start_page + i];
    }
    for (UINT32 i = 0; i < plan.y_dummy_pages; ++i) {
        out_pas[n++] = dummy_pa;
    }
    for (UINT32 i = 0; i < plan.uv_real_pages; ++i) {
        out_pas[n++] = surf_pas[plan.uv_start_page + i];
    }
    for (UINT32 i = 0; i < plan.uv_dummy_pages; ++i) {
        out_pas[n++] = dummy_pa;
    }
    *out_count = n;
    return kSurfaceOk;
}

/* ================================================================== *
 * 3. 核内传输适配器
 * ================================================================== */
#if !defined(DAGU_VIDEO_HOST_TEST)

/* XNU 的 `vm_offset_t vm_kernel_slide` 由 `<mach/vm_param.h>` 在全局作用域声明，
 * 已用 nm 在本机 kernel.macho 上确认导出 `_vm_kernel_slide`（__DATA_CONST,__const）。 */

namespace {

/* 绑定表：与 _work/modules/video/m2-iosurface-bind-table.md §1 一一对应。
 * 全部 13 条在 21H461 dagu kernel.macho 内逐字节读过首指令。 */
const SurfaceBindEntry kBindTable[] = {
    /* name                          dagu VA                   8 字节序言 */
    { "IOSurfaceRoot::lookupSurface", 0xfffffff004baa72cULL, { 0xf6, 0x57, 0xbd, 0xa9, 0xf4, 0x4f, 0x01, 0xa9 } },
    { "IOSurface::deviceLockSurface", 0xfffffff004ba0f70ULL, { 0xf4, 0x4f, 0xbe, 0xa9, 0xfd, 0x7b, 0x01, 0xa9 } },
    { "IOSurface::deviceUnlockSurface", 0xfffffff004ba0fc8ULL, { 0xf4, 0x4f, 0xbe, 0xa9, 0xfd, 0x7b, 0x01, 0xa9 } },
    { "IOSurface::getMemoryObject", 0xfffffff004b9ead0ULL, { 0x00, 0x18, 0x40, 0xf9, 0xc0, 0x03, 0x5f, 0xd6 } },
    { "IOSurface::getID", 0xfffffff004b9ebb4ULL, { 0x00, 0x10, 0x40, 0xb9, 0xc0, 0x03, 0x5f, 0xd6 } },
    { "IOSurface::getSeed", 0xfffffff004b9ec14ULL, { 0x00, 0x9c, 0x40, 0xb9, 0xc0, 0x03, 0x5f, 0xd6 } },
    { "IOSurface::getPixelFormat", 0xfffffff004b9ebacULL, { 0x00, 0x80, 0x40, 0xb9, 0xc0, 0x03, 0x5f, 0xd6 } },
    { "IOSurface::getPlaneCount", 0xfffffff004b9ebf4ULL, { 0x00, 0x98, 0x40, 0xb9, 0xc0, 0x03, 0x5f, 0xd6 } },
    /* G1..G5：序言都是 stp x29,x30 / mov x29,sp，靠函数体里的 add x8,#imm 区分语义 */
    { "IOSurface::getPlaneOffset(G1)", 0xfffffff004b9ed10ULL, { 0xfd, 0x7b, 0xbf, 0xa9, 0xfd, 0x03, 0x00, 0x91 } },
    { "IOSurface::getAllocSizeOfPlane(G2)", 0xfffffff004b9ede4ULL, { 0xfd, 0x7b, 0xbf, 0xa9, 0xfd, 0x03, 0x00, 0x91 } },
    { "IOSurface::getWidthOfPlane(G3)", 0xfffffff004b9eeb8ULL, { 0xfd, 0x7b, 0xbf, 0xa9, 0xfd, 0x03, 0x00, 0x91 } },
    { "IOSurface::getHeightOfPlane(G4)", 0xfffffff004b9ef84ULL, { 0xfd, 0x7b, 0xbf, 0xa9, 0xfd, 0x03, 0x00, 0x91 } },
    { "IOSurface::getBytesPerRowOfPlane(G5)", 0xfffffff004b9f1fcULL, { 0xfd, 0x7b, 0xbf, 0xa9, 0xfd, 0x03, 0x00, 0x91 } },
};

const UINT32 kBindCount = static_cast<UINT32>(sizeof(kBindTable) / sizeof(kBindTable[0]));

/* 表下标（与 kBindTable 顺序绑定，避免满屏魔数） */
enum : UINT32 {
    kIdxLookup = 0, kIdxLock, kIdxUnlock, kIdxMemObj, kIdxId, kIdxSeed,
    kIdxPixelFormat, kIdxPlaneCount, kIdxPlaneOffset, kIdxPlaneAlloc,
    kIdxPlaneWidth, kIdxPlaneHeight, kIdxPlaneBpr
};

/* 解引用后的函数指针（全部 POD；零初始化，无动态构造） */
typedef VOID  *(*KF_Lookup)(VOID *root, UINT32 id, VOID *task);
typedef INT32  (*KF_Lock)(VOID *surface, UINT32 options);
typedef VOID  *(*KF_GetMem)(VOID *surface);
typedef UINT32 (*KF_GetU32)(VOID *surface);
typedef UINT64 (*KF_GetPlane)(VOID *surface, UINT32 plane);

struct KernelFns {
    KF_Lookup   lookup;
    KF_Lock     lock;
    KF_Lock     unlock;
    KF_GetMem   get_mem;
    KF_GetU32   get_id;
    KF_GetU32   get_seed;
    KF_GetU32   get_pixel_format;
    KF_GetU32   get_plane_count;
    KF_GetPlane plane_offset;
    KF_GetPlane plane_alloc;
    KF_GetPlane plane_width;
    KF_GetPlane plane_height;
    KF_GetPlane plane_bpr;
};

KernelFns  gFns;                  /* 零初始化 */
IOService *gRoot = nullptr;       /* +1 retained，进程内唯一 */
BOOL       gRootTried = false;
BOOL       gBound = false;
UINT64     gSlide = 0u;
SurfaceLogFn gLog = nullptr;

CHAR8 gLine[384];                 /* 日志拼装缓冲（失败路径用；v142 由 224 加长） */

/* ---- 无 printf 的行拼装 ---- */
UINT32 AppendStr(CHAR8 *b, UINT32 at, UINT32 cap, const CHAR8 *s)
{
    for (UINT32 i = 0; s[i] != 0 && at + 1u < cap; ++i) {
        b[at++] = s[i];
    }
    b[at < cap ? at : cap - 1u] = 0;
    return at;
}

UINT32 AppendHex(CHAR8 *b, UINT32 at, UINT32 cap, UINT64 v)
{
    CHAR8 tmp[16];
    UINT32 n = 0;
    if (v == 0u) {
        tmp[n++] = '0';
    }
    while (v != 0u && n < static_cast<UINT32>(sizeof(tmp))) {
        const UINT32 d = static_cast<UINT32>(v & 0xFu);
        tmp[n++] = static_cast<CHAR8>((d < 10u) ? ('0' + d) : ('a' + d - 10u));
        v >>= 4;
    }
    if (at + 1u < cap) {
        b[at++] = '0';
    }
    if (at + 1u < cap) {
        b[at++] = 'x';
    }
    while (n > 0u && at + 1u < cap) {
        b[at++] = tmp[--n];
    }
    b[at < cap ? at : cap - 1u] = 0;
    return at;
}

UINT32 AppendByteHex(CHAR8 *b, UINT32 at, UINT32 cap, UINT8 v)
{
    const CHAR8 hex[17] = "0123456789abcdef";
    if (at + 1u < cap) {
        b[at++] = hex[(v >> 4) & 0xFu];
    }
    if (at + 1u < cap) {
        b[at++] = hex[v & 0xFu];
    }
    b[at < cap ? at : cap - 1u] = 0;
    return at;
}

/* KernelLog —— 本 TU 的核内日志出口：把一行**已格式化**的文本交给 SetKernelSurfaceLog
 * 注入的 sink（本包禁止裸 kprintf/IOLog，日志一律注入）。没有注入就完全静默。
 * host 构建下整段不编译，因此 host 侧对 KernelLog 零引用。 */
VOID KernelLog(const CHAR8 *line)
{
    if (gLog != nullptr) {
        gLog(line);
    }
}

VOID EmitLine(VOID)
{
    KernelLog(gLine);
}

UINT32 AppendDec(CHAR8 *b, UINT32 at, UINT32 cap, UINT64 v)
{
    CHAR8 tmp[20];
    UINT32 n = 0u;
    if (v == 0u) {
        tmp[n++] = '0';
    }
    while (v != 0u && n < static_cast<UINT32>(sizeof(tmp))) {
        tmp[n++] = static_cast<CHAR8>('0' + static_cast<UINT32>(v % 10u));
        v /= 10u;
    }
    while (n > 0u && at + 1u < cap) {
        b[at++] = tmp[--n];
    }
    b[at < cap ? at : cap - 1u] = 0;
    return at;
}

UINT32 AppendI32(CHAR8 *b, UINT32 at, UINT32 cap, INT32 v)
{
    if (v < 0) {
        if (at + 1u < cap) {
            b[at++] = '-';
        }
        /* 先 +1 再取补，避免 INT32_MIN 直接取绝对值溢出 */
        const UINT32 mag = static_cast<UINT32>(-(v + 1)) + 1u;
        return AppendDec(b, at, cap, static_cast<UINT64>(mag));
    }
    return AppendDec(b, at, cap, static_cast<UINT64>(v));
}

/* v142：CopyIris2Nv12ToSurface 的唯一失败出口 —— 一行诊断。iPadOS 1080p 的 `rc=-9`
 * 恰恰是"目标几何从日志里看不出来"导致的，所以这里把 surface 的真实 pixel_format /
 * size 以及两个 plane 的 w/h/bpr/off/alloc 全部打出来（字段与 kext 的 G1..G5 一一对应）：
 *   nv12 copy fail rc=%d src=%ux%u(st=%u sl=%u sz=%u)
 *                  dst(sz=%u fmt=0x%08x pl=%u p0=WxH/bpr@off+alloc p1=...) */
INT32 Nv12CopyFail(INT32 rc, const UINT8 *src_base, UINT32 src_size, UINT32 src_y_stride,
                   UINT32 src_y_scanlines, UINT32 width, UINT32 height,
                   const MappedSurface *dst)
{
    (VOID)src_base;
    const UINT32 cap = static_cast<UINT32>(sizeof(gLine));
    UINT32 at = 0;
    at = AppendStr(gLine, at, cap, "nv12 copy fail rc=");
    at = AppendI32(gLine, at, cap, rc);
    at = AppendStr(gLine, at, cap, " src=");
    at = AppendDec(gLine, at, cap, static_cast<UINT64>(width));
    at = AppendStr(gLine, at, cap, "x");
    at = AppendDec(gLine, at, cap, static_cast<UINT64>(height));
    at = AppendStr(gLine, at, cap, "(st=");
    at = AppendDec(gLine, at, cap, static_cast<UINT64>(src_y_stride));
    at = AppendStr(gLine, at, cap, " sl=");
    at = AppendDec(gLine, at, cap, static_cast<UINT64>(src_y_scanlines));
    at = AppendStr(gLine, at, cap, " sz=");
    at = AppendDec(gLine, at, cap, static_cast<UINT64>(src_size));
    at = AppendStr(gLine, at, cap, ") dst(sz=");
    at = AppendDec(gLine, at, cap, static_cast<UINT64>(dst->size));
    at = AppendStr(gLine, at, cap, " fmt=");
    at = AppendHex(gLine, at, cap, static_cast<UINT64>(dst->pixel_format));
    at = AppendStr(gLine, at, cap, " pl=");
    at = AppendDec(gLine, at, cap, static_cast<UINT64>(dst->plane_count));
    for (UINT32 p = 0; p < kSurfaceMaxPlanes; ++p) {
        at = AppendStr(gLine, at, cap, (p == 0u) ? " p0=" : " p1=");
        at = AppendDec(gLine, at, cap, static_cast<UINT64>(dst->planes[p].width));
        at = AppendStr(gLine, at, cap, "x");
        at = AppendDec(gLine, at, cap, static_cast<UINT64>(dst->planes[p].height));
        at = AppendStr(gLine, at, cap, "/");
        at = AppendDec(gLine, at, cap, static_cast<UINT64>(dst->planes[p].bytes_per_row));
        at = AppendStr(gLine, at, cap, "@");
        at = AppendDec(gLine, at, cap, static_cast<UINT64>(dst->planes[p].offset));
        at = AppendStr(gLine, at, cap, "+");
        at = AppendDec(gLine, at, cap, static_cast<UINT64>(dst->planes[p].alloc_size));
    }
    AppendStr(gLine, at, cap, ")");
    KernelLog(gLine);
    return rc;
}

/* ---- 服务解析（lazy，缓存 + retained） ---- */
BOOL ResolveRoot(VOID)
{
    if (gRootTried) {
        return gRoot != nullptr;
    }
    gRootTried = true;

    const CHAR8 *names[2] = { "IOSurfaceRoot", "IOCoreSurfaceRoot" };
    for (UINT32 i = 0; i < 2u && gRoot == nullptr; ++i) {
        OSDictionary *match = IOService::serviceMatching(names[i]);
        if (match == nullptr) {
            continue;
        }
        gRoot = IOService::copyMatchingService(match);   /* +1 retained；无匹配则 NULL */
        match->release();
    }

    if (gRoot == nullptr) {
        UINT32 at = 0;
        at = AppendStr(gLine, at, static_cast<UINT32>(sizeof(gLine)),
                       "IOSurface bind: IOSurfaceRoot service not found");
        EmitLine();
        return false;
    }
    return true;
}

/* ---- 序言解析：候选 = {dagu_va + slide, dagu_va}，两个都过校验才采用 ---- */
const UINT8 *VaToBytes(UINT64 va)
{
    return reinterpret_cast<const UINT8 *>(static_cast<UINTPTR>(va));
}

BOOL ResolveEntry(const SurfaceBindEntry &e, UINT64 *out_va)
{
    const UINT64 cand[2] = { e.dagu_va + gSlide, e.dagu_va };
    for (UINT32 i = 0; i < 2u; ++i) {
        if (VerifyPrologueBytes(VaToBytes(cand[i]), e.prologue)) {
            *out_va = cand[i];
            return true;
        }
    }

    if (gLog == nullptr) {
        return false;
    }
    const UINT32 cap = static_cast<UINT32>(sizeof(gLine));
    UINT32 at = 0;
    at = AppendStr(gLine, at, cap, "IOSurface bind MISMATCH ");
    at = AppendStr(gLine, at, cap, e.name);
    at = AppendStr(gLine, at, cap, " va=");
    at = AppendHex(gLine, at, cap, cand[0]);
    at = AppendStr(gLine, at, cap, " link=");
    at = AppendHex(gLine, at, cap, e.dagu_va);
    at = AppendStr(gLine, at, cap, " exp=");
    for (UINT32 i = 0; i < kSurfacePrologueBytes; ++i) {
        at = AppendByteHex(gLine, at, cap, e.prologue[i]);
    }
    at = AppendStr(gLine, at, cap, " got=");
    const UINT8 *got = VaToBytes(cand[0]);
    for (UINT32 i = 0; i < kSurfacePrologueBytes; ++i) {
        at = AppendByteHex(gLine, at, cap, got[i]);
    }
    EmitLine();
    return false;
}

/* ---- 核内 ops 实现 ---- */
VOID *KTrampolineLookup(VOID *ctx, UINT32 surface_id, VOID *task)
{
    (VOID)ctx;
    if (gFns.lookup == nullptr || gRoot == nullptr) {
        return nullptr;
    }
    return gFns.lookup(reinterpret_cast<VOID *>(gRoot), surface_id, task);
}

VOID KTrampolineRelease(VOID *ctx, VOID *surface)
{
    (VOID)ctx;
    if (surface != nullptr) {
        reinterpret_cast<OSObject *>(surface)->release();
    }
}

INT32 KTrampolineLock(VOID *ctx, VOID *surface, UINT32 options)
{
    (VOID)ctx;
    if (surface == nullptr || gFns.lock == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    const INT32 rc = gFns.lock(surface, options);
    return (rc == 0) ? kSurfaceOk : kSurfaceErrLock;
}

INT32 KTrampolineUnlock(VOID *ctx, VOID *surface, UINT32 options)
{
    (VOID)ctx;
    if (surface == nullptr || gFns.unlock == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    const INT32 rc = gFns.unlock(surface, options);
    return (rc == 0) ? kSurfaceOk : kSurfaceErrLock;
}

VOID *KTrampolineGetMemDesc(VOID *ctx, VOID *surface)
{
    (VOID)ctx;
    if (surface == nullptr || gFns.get_mem == nullptr) {
        return nullptr;
    }
    return gFns.get_mem(surface);
}

/* IOMemoryDescriptor → IOMemoryMap：prepare(kIODirectionInOut) + map(kIOMapPrefault)。
 * 这条链用的都是 kernel.macho 里确实导出的公开 IOKit KPI（见归档 §1）。 */
INT32 KTrampolineMapMemDesc(VOID *ctx, VOID *mem_desc, VOID **out_map,
                            UINT8 **out_va, UINT32 *out_size)
{
    (VOID)ctx;
    if (mem_desc == nullptr || out_map == nullptr || out_va == nullptr || out_size == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    IOMemoryDescriptor *desc = reinterpret_cast<IOMemoryDescriptor *>(mem_desc);
    desc->retain();
    if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        desc->release();
        return kSurfaceErrMap;
    }
    /* v149：map() 必须带 kIOMapPrefault。
     * v148b 真机：4K60 HEVC 前 2 秒 copy=38~40ms，根因不是行拷贝慢，而是这张 12.4MB
     * IOSurface 的内核映射是**冷页** —— 首次写入每页一次缺页，~3000 次页表异常把热页
     * 4.5ms 抬到 40ms。kIOMapPrefault 让 map() 走
     * vm_map_enter_mem_object_prefault()，把 prepare() 已被 wire 好的 UPL 页一次
     * pmap_enter 完，写完即热页。
     * 只加 prefault，**绝不**加 kIOMapWriteCombineCache / kIOMapInhibitCache：默认
     * cached 映射是 CPU 与 Metal/CoreVideo 共用的唯一安全选择（arm64 上改 cache 属性
     * 会造成缓存别名，画面偶发撕裂/花屏）。
     * 前提（内核 vm_map_enter_mem_object_helper 明确要求）：_wireCount != 0 且
     * _memoryEntries != NULL —— 就是上面那次 prepare(kIODirectionInOut)；prepare 失败
     * 已提前返回，所以这里的 prefault 语义上是"顺带"的。
     * 防御性回落：prefault 失败时 createMappingInTask() 会先
     * IOMemoryDescriptorMapDealloc() 掉已经分配的那段映射
     * （iokit/Kernel/IOMemoryDescriptor.cpp 里 `if ((KERN_SUCCESS != err) && didAlloc)`），
     * 因此再调一次不带 prefault 的 map() 是**干净**的重试：不泄漏、不重复映射，最坏
     * 只是回到 v148b 的冷页行为（正确性不受影响，只少一点加速）。 */
    IOMemoryMap *map = desc->map(static_cast<IOOptionBits>(kIOMapPrefault));
    if (map == nullptr) {
        map = desc->map();
    }
    if (map == nullptr) {
        (VOID)desc->complete(kIODirectionInOut);
        desc->release();
        return kSurfaceErrMap;
    }
    const UINT64 len = static_cast<UINT64>(map->getLength());
    if (len == 0u || len > 0xFFFFFFFFULL) {
        map->release();
        (VOID)desc->complete(kIODirectionInOut);
        desc->release();
        return kSurfaceErrMap;
    }
    *out_map = map;
    *out_va = reinterpret_cast<UINT8 *>(static_cast<UINTPTR>(map->getVirtualAddress()));
    *out_size = static_cast<UINT32>(len);
    return kSurfaceOk;
}

VOID KTrampolineUnmapMemDesc(VOID *ctx, VOID *mem_map, VOID *mem_desc)
{
    (VOID)ctx;
    if (mem_map != nullptr) {
        reinterpret_cast<IOMemoryMap *>(mem_map)->release();
    }
    if (mem_desc != nullptr) {
        IOMemoryDescriptor *desc = reinterpret_cast<IOMemoryDescriptor *>(mem_desc);
        (VOID)desc->complete(kIODirectionInOut);
        desc->release();
    }
}

/* 几何只用已验证的 getter（G1..G5 + pixelFormat + planeCount），
 * 不裸读 [surface+0x180]，避开野指针风险。 */
INT32 KTrampolineQueryGeometry(VOID *ctx, VOID *surface, MappedSurface *out)
{
    (VOID)ctx;
    if (surface == nullptr || out == nullptr || gFns.plane_width == nullptr ||
        gFns.plane_height == nullptr || gFns.plane_bpr == nullptr ||
        gFns.plane_offset == nullptr || gFns.plane_alloc == nullptr ||
        gFns.get_plane_count == nullptr || gFns.get_pixel_format == nullptr) {
        return kSurfaceErrInvalidArg;
    }

    const UINT32 planes = gFns.get_plane_count(surface);
    out->plane_count = (planes > kSurfaceMaxPlanes) ? kSurfaceMaxPlanes : planes;
    out->pixel_format = gFns.get_pixel_format(surface);

    for (UINT32 p = 0; p < kSurfaceMaxPlanes; ++p) {
        if (p >= out->plane_count && p != 0u) {
            break;   /* plane 0 即使 planeCount==0（packed）也照样填 */
        }
        const UINT64 w = gFns.plane_width(surface, p);
        const UINT64 h = gFns.plane_height(surface, p);
        const UINT64 bpr = gFns.plane_bpr(surface, p);
        const UINT64 off = gFns.plane_offset(surface, p);
        const UINT64 alloc = gFns.plane_alloc(surface, p);
        if (w > 0xFFFFFFFFULL || h > 0xFFFFFFFFULL || bpr > 0xFFFFFFFFULL ||
            off > 0xFFFFFFFFULL || alloc > 0xFFFFFFFFULL) {
            return kSurfaceErrGeometry;
        }
        out->planes[p].width = static_cast<UINT32>(w);
        out->planes[p].height = static_cast<UINT32>(h);
        out->planes[p].bytes_per_row = static_cast<UINT32>(bpr);
        out->planes[p].offset = static_cast<UINT32>(off);
        out->planes[p].alloc_size = static_cast<UINT32>(alloc);
    }

    out->width = out->planes[0].width;
    out->height = out->planes[0].height;
    /* 判定集中在 SurfaceGeometryUsable()：size==0 一律拒；1D raw-byte surface
     * （videocodecd 的码流 ring）放行；其余仍走严格 2D（v139 实测根因）。 */
    if (SurfaceGeometryUsable(out) == false) {
        return kSurfaceErrGeometry;
    }
    return kSurfaceOk;
}

/* ctr_el0 → 行宽；dc cvac（Clean to PoC）全范围 + dsb sy。
 *
 * v148：这里原来是 `dc civac`（clean & invalidate）。画面缓冲是 CPU 写 → GPU/DPU
 * 读的**单向**交接：行已经由 memcpy 写进缓存，只需要把 dirty line 刷到 PoC 供外设
 * 读；把它 invalidate 掉只会让后续任何一次 CPU 读重新从 DRAM 拉，且对 13.27MB 的
 * 4K NV12 来说 civac 的代价并不比 cvac 低。CVAC 足够（ARM ARM：Clean by VA to PoC，
 * 不具备 invalidate 语义），也不会影响 dsb sy 的完成序。 */
VOID KTrampolineCacheClean(VOID *ctx, VOID *va, UINT32 len)
{
    (VOID)ctx;
    if (va == nullptr || len == 0u) {
        return;
    }
    UINT64 ctr = 0u;
    __asm__ __volatile__("mrs %0, ctr_el0" : "=r"(ctr));
    const UINTPTR line = static_cast<UINTPTR>(4u) << ((ctr >> 16) & 0xFu);
    if (line == 0u) {
        return;
    }
    UINTPTR p = static_cast<UINTPTR>(reinterpret_cast<UINTPTR>(va)) & ~(line - 1u);
    const UINTPTR end =
        (static_cast<UINTPTR>(reinterpret_cast<UINTPTR>(va)) + static_cast<UINTPTR>(len) +
         line - 1u) & ~(line - 1u);
    for (; p < end; p += line) {
        __asm__ __volatile__("dc cvac, %0" ::"r"(p) : "memory");
    }
    __asm__ __volatile__("dsb sy" ::: "memory");
}

/* IOMemoryDescriptor → 4 KB 物理页表。逐段展开的写法和 Iris2Device.cpp:2415-2439
 * （KernelMemAllocSg 里那条 pageable SG 分配）逐字同构 —— 那段在真机上已经把
 * 1080p/4K 的会话缓冲散映射进 SMMU 并跑了整轮解码，是本仓唯一被实机验证过的
 * getPhysicalSegment 用法，所以这里不发明第二种：
 *   - off 以**字节**为单位向前推进，步长 = 本段页数 * 4096；
 *   - 只接受 `pa != 0 && seg >= 4096 && (pa & 0xFFF) == 0` 的段，
 *     任何一条不满足就整表放弃（返回负值 ⇒ 调用方回退 memcpy）。
 * 注意 getLength() 可能不是 4096 的整数倍（IOSurface 的 allocSize 通常对齐，
 * 但绝不假设），必须向上取整页数，否则最后半页会漏掉。 */
INT32 KTrampolineGetPhysPages(VOID *ctx, VOID *mem_desc, UINT64 *out_pas, UINT32 cap_pages,
                              UINT32 *out_count)
{
    (VOID)ctx;
    if (mem_desc == nullptr || out_pas == nullptr || out_count == nullptr) {
        return kSurfaceErrInvalidArg;
    }
    *out_count = 0u;

    constexpr UINT32 kPageBytes = 4096u;
    IOMemoryDescriptor *desc = reinterpret_cast<IOMemoryDescriptor *>(mem_desc);
    const IOByteCount len = desc->getLength();
    if (len == 0u) {
        return kSurfaceErrInvalidArg;
    }
    const UINT32 pages =
        static_cast<UINT32>((static_cast<UINT64>(len) + kPageBytes - 1u) / kPageBytes);
    if (pages == 0u) {
        return kSurfaceErrInvalidArg;
    }
    if (pages > cap_pages) {
        return kSurfaceErrBounds;   /* 调用方按 < 返回值 > 回退，不写越界 */
    }

    IOByteCount off = 0u;
    UINT32 filled = 0u;
    while (filled < pages) {
        IOByteCount seg = 0u;
        const IOPhysicalAddress pa = desc->getPhysicalSegment(off, &seg);
        if (pa == 0u || seg < kPageBytes || (pa & (kPageBytes - 1u)) != 0u) {
            return kSurfaceErrMap;
        }
        const UINT32 seg_pages = static_cast<UINT32>(seg / kPageBytes);
        if (seg_pages == 0u) {
            return kSurfaceErrMap;
        }
        for (UINT32 i = 0u; i < seg_pages && filled < pages; ++i) {
            out_pas[filled] =
                static_cast<UINT64>(pa) + static_cast<UINT64>(i) * kPageBytes;
            ++filled;
        }
        off += static_cast<IOByteCount>(seg_pages) * kPageBytes;
    }

    *out_count = filled;
    return kSurfaceOk;
}

/* v152：cache clean & invalidate（`dc civac` + `dsb sy`），供"首次把 IOSurface 交给
 * IRIS2 DMA"这一次调用。与上面的 KTrampolineCacheClean 是**两种不同语义**，不能合并：
 *   cache_clean      = dc cvac  ：CPU 写完一帧像素后单向刷到 PoC 给 DPU/Metal 读；
 *   cache_inv_clean  = dc civac ：把这块内存里"初始零页的脏行"彻底作废 —— 若只 clean
 *                     不 invalidate，日后那些 zero line 被回写就会覆盖 IRIS2 刚 DMA
 *                     进来的解码结果（画面零星花块，且极难定位）。
 * 行宽同样取 ctr_el0，逻辑与 CacheClean 保持同构以便对照阅读。 */
VOID KTrampolineCacheInvClean(VOID *ctx, VOID *va, UINT32 len)
{
    (VOID)ctx;
    if (va == nullptr || len == 0u) {
        return;
    }
    UINT64 ctr = 0u;
    __asm__ __volatile__("mrs %0, ctr_el0" : "=r"(ctr));
    const UINTPTR line = static_cast<UINTPTR>(4u) << ((ctr >> 16) & 0xFu);
    if (line == 0u) {
        return;
    }
    UINTPTR p = static_cast<UINTPTR>(reinterpret_cast<UINTPTR>(va)) & ~(line - 1u);
    const UINTPTR end =
        (static_cast<UINTPTR>(reinterpret_cast<UINTPTR>(va)) + static_cast<UINTPTR>(len) +
         line - 1u) & ~(line - 1u);
    for (; p < end; p += line) {
        __asm__ __volatile__("dc civac, %0" ::"r"(p) : "memory");
    }
    __asm__ __volatile__("dsb sy" ::: "memory");
}

/* v153：逐 4 KiB 物理页查 pmap_cache_attributes 是否带 VM_MEM_NOT_CACHEABLE (0x4)。
 * fail-closed 纪律（对齐 A650BoArena.cpp:136-156）：
 *   - 空指针 / count == 0 / PA 非法（0 或未按 4 KiB 对齐）⇒ false；
 *   - 不在内核 DRAM 管辖内的物理页（!pmap_valid_address）跳过，但若整表没有任何
 *     内核 DRAM 页被检出（checked == 0）仍 fail-closed 返回 false；
 *   - 只要有任意 1 页不带 VM_MEM_NOT_CACHEABLE，立刻回填该页属性并返回 false。 */
BOOL KTrampolinePagesUncached(VOID *ctx, const UINT64 *pas, UINT32 count,
                              UINT32 *out_sample_attr)
{
    (VOID)ctx;
    constexpr UINT32 kWimgNotCacheable = 0x4u;  /* VM_MEM_NOT_CACHEABLE */
    if (out_sample_attr != nullptr) {
        *out_sample_attr = 0u;
    }
    if (pas == nullptr || count == 0u) {
        return false;
    }
    UINT32 sample = 0u;
    UINT32 checked = 0u;
    for (UINT32 i = 0u; i < count; ++i) {
        const UINT64 pa = pas[i];
        if (pa == 0u || (pa & 0xFFFull) != 0u) {
            return false;
        }
        if (!pmap_valid_address(pa)) {
            continue;
        }
        ++checked;
        const UINT32 attr =
            static_cast<UINT32>(pmap_cache_attributes(static_cast<unsigned int>(pa >> 12)));
        if (sample == 0u) {
            sample = attr;
        }
        if ((attr & kWimgNotCacheable) == 0u) {
            if (out_sample_attr != nullptr) {
                *out_sample_attr = attr;
            }
            return false;
        }
    }
    if (checked == 0u) {
        return false;
    }
    if (out_sample_attr != nullptr) {
        *out_sample_attr = sample;
    }
    return true;
}

}  /* namespace */

VOID SetKernelSurfaceLog(SurfaceLogFn fn)
{
    gLog = fn;
}

BOOL MakeKernelSurfaceOps(SurfaceOps *out)
{
    if (out == nullptr) {
        return false;
    }
    if (!ResolveRoot()) {
        return false;
    }

    if (gSlide == 0u) {
        gSlide = static_cast<UINT64>(::vm_kernel_slide);
    }

    /* 阶段 1：13 条全部过序言校验（任何一条不符 ⇒ 整体拒绝，不缓存半个表） */
    UINT64 vas[kBindCount];
    for (UINT32 i = 0; i < kBindCount; ++i) {
        vas[i] = 0u;
        if (!ResolveEntry(kBindTable[i], &vas[i])) {
            return false;
        }
    }

    /* 阶段 2：校验通过后才落函数指针 */
    gFns.lookup            = reinterpret_cast<KF_Lookup>(static_cast<UINTPTR>(vas[kIdxLookup]));
    gFns.lock              = reinterpret_cast<KF_Lock>(static_cast<UINTPTR>(vas[kIdxLock]));
    gFns.unlock            = reinterpret_cast<KF_Lock>(static_cast<UINTPTR>(vas[kIdxUnlock]));
    gFns.get_mem           = reinterpret_cast<KF_GetMem>(static_cast<UINTPTR>(vas[kIdxMemObj]));
    gFns.get_id            = reinterpret_cast<KF_GetU32>(static_cast<UINTPTR>(vas[kIdxId]));
    gFns.get_seed          = reinterpret_cast<KF_GetU32>(static_cast<UINTPTR>(vas[kIdxSeed]));
    gFns.get_pixel_format  = reinterpret_cast<KF_GetU32>(static_cast<UINTPTR>(vas[kIdxPixelFormat]));
    gFns.get_plane_count   = reinterpret_cast<KF_GetU32>(static_cast<UINTPTR>(vas[kIdxPlaneCount]));
    gFns.plane_offset      = reinterpret_cast<KF_GetPlane>(static_cast<UINTPTR>(vas[kIdxPlaneOffset]));
    gFns.plane_alloc       = reinterpret_cast<KF_GetPlane>(static_cast<UINTPTR>(vas[kIdxPlaneAlloc]));
    gFns.plane_width       = reinterpret_cast<KF_GetPlane>(static_cast<UINTPTR>(vas[kIdxPlaneWidth]));
    gFns.plane_height      = reinterpret_cast<KF_GetPlane>(static_cast<UINTPTR>(vas[kIdxPlaneHeight]));
    gFns.plane_bpr         = reinterpret_cast<KF_GetPlane>(static_cast<UINTPTR>(vas[kIdxPlaneBpr]));

    ZeroBytes(out, sizeof(*out));
    out->lookup_surface = &KTrampolineLookup;
    out->release_surface = &KTrampolineRelease;
    out->device_lock = &KTrampolineLock;
    out->device_unlock = &KTrampolineUnlock;
    out->get_mem_desc = &KTrampolineGetMemDesc;
    out->map_mem_desc = &KTrampolineMapMemDesc;
    out->unmap_mem_desc = &KTrampolineUnmapMemDesc;
    out->query_geometry = &KTrampolineQueryGeometry;
    out->cache_clean = &KTrampolineCacheClean;
    out->get_phys_pages = &KTrampolineGetPhysPages;
    out->cache_inv_clean = &KTrampolineCacheInvClean;
    out->pages_uncached = &KTrampolinePagesUncached;
    out->ctx = reinterpret_cast<VOID *>(gRoot);

    gBound = true;

    if (gLog != nullptr) {
        const UINT32 cap = static_cast<UINT32>(sizeof(gLine));
        UINT32 at = 0;
        at = AppendStr(gLine, at, cap, "IOSurface bind ok: 13/13 prologues verified, slide=");
        at = AppendHex(gLine, at, cap, gSlide);
        at = AppendStr(gLine, at, cap, " root=");
        at = AppendHex(gLine, at, cap, static_cast<UINT64>(reinterpret_cast<UINTPTR>(gRoot)));
        EmitLine();
    }
    return true;
}

#endif /* !DAGU_VIDEO_HOST_TEST */

}  /* namespace dagu_video */

/* DaguVideoSurface.h —— IOSurface 桥接层（M2 Wave 1）
 *
 * 目标：把"按 dagu VA 绑定 IOSurface KPI"这件事收敛成**一个 host 可单测的纯 C++ 核**，
 * 再在 `#if !defined(DAGU_VIDEO_HOST_TEST)` 后面挂一个很薄的核内传输适配器。
 *
 * 三层结构（本文件只声明，实现见 DaguVideoSurface.cpp）：
 *   1. 纯 freestanding 核（host + 内核都能编，不含任何 <IOKit/...>）：
 *        SurfaceBindEntry / VerifyPrologueBytes / SurfacePlaneInfo / MappedSurface /
 *        SurfaceOps（函数指针表）/ SurfaceBridge / CopyIris2Nv12ToSurface
 *   2. 核内传输适配器（只有内核侧编）：
 *        MakeKernelSurfaceOps()：解析 IOSurfaceRoot、校验 13 条 8 字节序言、
 *        把 lookup/lock/unlock/memdesc/map/geometry/cache 填进 SurfaceOps。
 *   3. 测试：tests/test_video_surface.cpp 用假 ops 覆盖全部失败回退（零泄漏）。
 *
 * 地址口径：`_work/modules/video/m2-iosurface-bind-table.md`（21H461 dagu kernel.macho，
 * 逐字节实证）。任何一条序言不符 ⇒ fail-closed，返回 kSurfaceErrPrologueMismatch，
 * **绝不** 跳进未校验地址。
 *
 * 约束（AGENTS.md §3.1）：只用 types.h 的宽度类型；无 STL；无异常/RTTI；
 * 无静态构造器（本文件所有类型都是 POD / 只带常量成员的类）。
 */
#ifndef DAGU_VIDEO_SURFACE_H
#define DAGU_VIDEO_SURFACE_H

#include "types.h"

namespace dagu_video {

/* ------------------------------------------------------------------ *
 * 返回码：0 = 成功，负值 = 失败（全部 fail-closed）
 * ------------------------------------------------------------------ */
enum SurfaceResult : INT32 {
    kSurfaceOk                    = 0,
    kSurfaceErrInvalidArg         = -1,   /* 参数/ops 表不完整 */
    kSurfaceErrLookup             = -2,   /* lookupSurface 没找到 surface */
    kSurfaceErrLock               = -3,   /* deviceLock/UnlockSurface 失败 */
    kSurfaceErrNoMemDesc          = -4,   /* getMemoryObject 返回空 */
    kSurfaceErrMap                = -5,   /* map_mem_desc 失败 / 映射为空 */
    kSurfaceErrGeometry           = -6,   /* 几何非法（w/h == 0 或越界） */
    kSurfaceErrPrologueMismatch   = -7,   /* 8 字节序言与绑定表不符 */
    kSurfaceErrNoRoot             = -8,   /* IOSurfaceRoot 服务未解析到 */
    kSurfaceErrBounds             = -9,   /* 源/目标范围越界 */
    kSurfaceErrUnsupportedFmt     = -10   /* v144：pixel_format 不受支持（'x420'/'xf20' 的
                                           * M3 槽位、'BGRA' 之类真未知格式） */
};

enum : UINT32 {
    kSurfacePrologueBytes = 8u,   /* 每条绑定校验的序言长度 */
    kSurfaceMaxPlanes     = 2u    /* NV12 最多用到 2 个 plane（Y / UV） */
};

/* ---- v144：iPadOS IOSurface 的像素格式 FourCC ----
 * '420v'/'420f' = 8bit 双平面 NV12（video / full range 两种 range 约定），
 * 'L008'        = 8bit 单平面 luma（灰度，只有 Y 没有 UV），
 * 'x420'/'xf20' = 10bit 双平面 P010（本版只登记，真 10bit 路径留到 M3）。 */
static constexpr UINT32 kPixelFmt420v = 0x34323076u;   /* '420v' 8bit bi-planar NV12, video range */
static constexpr UINT32 kPixelFmt420f = 0x34323066u;   /* '420f' 8bit bi-planar NV12, full range  */
static constexpr UINT32 kPixelFmtL008 = 0x4C303038u;   /* 'L008' 8bit 1-plane luma-only          */
static constexpr UINT32 kPixelFmtX420 = 0x78343230u;   /* 'x420' 10bit bi-planar P010, video     */
static constexpr UINT32 kPixelFmtXf20 = 0x78663230u;   /* 'xf20' 10bit bi-planar P010, full      */

/* '420v' 的历史别名（AppleD5500 的测试与日志一直在用这个名字）。 */
enum : UINT32 {
    kSurfaceNv12PixelFormat = kPixelFmt420v
};

/* 拷贝分派种类 —— ClassifySurfaceFormat() 的唯一产出。
 * 这是 O(1) `switch (pixel_format)` 分派的结果，任何格式都不会再先当 NV12 试一遍。 */
enum SurfaceCopyKind : UINT32 {
    kSurfaceCopyUnsupported = 0,   /* 未知/不支持 → kSurfaceErrUnsupportedFmt */
    kSurfaceCopyNv12BiPlanar = 1,  /* '420v'/'420f'；以及 pixel_format==0 的旧版合成几何 */
    kSurfaceCopyLumaOnly8    = 2,  /* 'L008'：单平面 8bit luma 逐行拷贝 */
    kSurfaceCopyP010BiPlanar = 3   /* 'x420'/'xf20'：M3 槽位，当前返回 kSurfaceErrUnsupportedFmt */
};

/* 像素格式 → 拷贝种类。纯函数、常量时间、无副作用（host 可单测）。
 *   '420v'/'420f' : plane_count >= 2 → NV12；否则 Unsupported
 *   'L008'        : plane_count <= 1 → LumaOnly8（iPadOS 21H461 实测 plane_count == 0，
 *                   却带着 width=1280/height=720/planes[0].bpr=1280）；
 *                   plane_count >= 2 → Unsupported（那是 Y+UV 双平面，不是 L008）
 *   'x420'/'xf20' : plane_count >= 2 → P010（M3 槽位）；否则 Unsupported
 *   0             : 旧版合成/mock 几何不带 pixel_format → 仍走 NV12（含 packed 回退）
 *   其它          : Unsupported */
SurfaceCopyKind ClassifySurfaceFormat(UINT32 pixel_format, UINT32 plane_count);

/* ------------------------------------------------------------------ *
 * 1. 序言校验：绑定的唯一闸门
 * ------------------------------------------------------------------ */
struct SurfaceBindEntry {
    const CHAR8 *name;            /* 符号语义名（日志用，必须是编译期字面量） */
    UINT64       dagu_va;         /* dagu kernel.macho 链接 VA（未加 slide） */
    UINT8        prologue[kSurfacePrologueBytes];   /* 该 VA 处真实首 8 字节 */
};

/* 8 字节逐一比较。actual/expected 任一为空 ⇒ false（空 == 不匹配）。 */
BOOL VerifyPrologueBytes(const UINT8 *actual, const UINT8 expected[kSurfacePrologueBytes]);

/* ------------------------------------------------------------------ *
 * 2. 几何与映射结果
 * ------------------------------------------------------------------ */
struct SurfacePlaneInfo {
    UINT32 width;          /* getWidthOfPlane  (G3) */
    UINT32 height;         /* getHeightOfPlane (G4) */
    UINT32 bytes_per_row;  /* getBytesPerRowOfPlane (G5) */
    UINT32 offset;         /* getPlaneOffset   (G1)，相对 surface 基址 */
    UINT32 alloc_size;     /* getAllocSizeOfPlane (G2)，0 = 未知，退回 size 边界 */
};

struct MappedSurface {
    VOID  *surface;        /* IOSurface*（+1 retained，由本层释放） */
    VOID  *mem_desc;       /* IOMemoryDescriptor*（借用 → 由 map_mem_desc 处 retain） */
    VOID  *mem_map;        /* IOMemoryMap* */
    UINT8 *va;             /* mem_map 的虚拟基址（= surface 平面 0 的 offset 基准） */
    UINT32 size;           /* mem_map 的长度（字节） */
    UINT32 surface_id;
    UINT32 width;
    UINT32 height;
    UINT32 pixel_format;   /* '420v' / '420f' / ... */
    UINT32 plane_count;
    SurfacePlaneInfo planes[kSurfaceMaxPlanes];
    BOOL   valid;          /* 只有 MapById 完整成功后才为 true */

    /* ---- v152：零拷贝 SMMU 映射缓存（全部由 ZeroMappedSurface 清零） ----
     * 一次成功映射后把 IOVA / 页数 / 字节数与"这份映射是按哪一对 coded 尺寸规划的"
     * 全部记住，同一 (coded_w, coded_h) 下不再重算几何、不再重复 MapScatter。
     * smmu_tried 兼作"试过了"标记：失败也置位 —— 坏几何重试一万次还是坏几何，
     * 置位后直接回退 memcpy。字段只追加在结构体末尾，现有字段的偏移与语义完全不变。 */
    UINT32 smmu_iova;      /* FTB/SMMU 返回的 IOVA 基址 */
    UINT32 smmu_pages;     /* SMMU 映射的 4 KB 页数（= PA 表长度） */
    UINT32 smmu_bytes;     /* = smmu_pages * 4096，即传给 FTB alloc_len 的 IOVA 字节数 */
    UINT32 smmu_coded_w;   /* 这份映射按哪一对 coded 尺寸规划 */
    UINT32 smmu_coded_h;
    BOOL   smmu_tried;     /* 该 (coded_w, coded_h) 已尝试过（成功/失败都算） */
};

/* 把一个 MappedSurface 归零（POD，无构造函数，避免静态构造器）。 */
VOID ZeroMappedSurface(MappedSurface *s);

/* ------------------------------------------------------------------ *
 * 3. SurfaceOps —— 函数指针表，让整个桥接层 100% host 可测
 * ------------------------------------------------------------------ *
 * 约定：
 *   - 所有回调的第一个参数都是 ctx（与 ops 的 ctx 字段同值）；
 *   - device_lock/device_unlock 返回 0 表示成功（kIOReturnSuccess）；
 *   - map_mem_desc 成功时必须填 out_map / out_va / out_size 三者；
 *   - query_geometry 只填 width/height/pixel_format/plane_count/planes[]；
 *   - cache_clean 可为空（host 测试用来记录范围，内核侧做 dc civac + dsb sy）。
 */
typedef VOID *(*SurfaceLookupFn)(VOID *ctx, UINT32 surface_id, VOID *task);
typedef VOID  (*SurfaceReleaseFn)(VOID *ctx, VOID *surface);
typedef INT32 (*SurfaceLockFn)(VOID *ctx, VOID *surface, UINT32 options);
typedef VOID *(*SurfaceGetMemDescFn)(VOID *ctx, VOID *surface);
typedef INT32 (*SurfaceMapMemDescFn)(VOID *ctx, VOID *mem_desc, VOID **out_map,
                                     UINT8 **out_va, UINT32 *out_size);
typedef VOID  (*SurfaceUnmapMemDescFn)(VOID *ctx, VOID *mem_map, VOID *mem_desc);
typedef INT32 (*SurfaceQueryGeometryFn)(VOID *ctx, VOID *surface, MappedSurface *out);
typedef VOID  (*SurfaceCacheCleanFn)(VOID *ctx, VOID *va, UINT32 len);

/* v152：把 IOMemoryDescriptor 摊平成 4 KB 物理页表（PA 数组）。
 *   out_pas 由调用方提供，cap_pages 是它的容量（页数）；
 *   *out_count 回填真正写进去的页数，成功时必须等于 ceil(getLength()/4096)。
 * host mock 可以不实现（nullptr）=> 零拷贝整体回退 memcpy。 */
typedef INT32 (*SurfaceGetPhysPagesFn)(VOID *ctx, VOID *mem_desc, UINT64 *out_pas,
                                       UINT32 cap_pages, UINT32 *out_count);

/* v153：查询物理页表 `pas[0..count-1]` 是否**全部**为非可缓存映射（pmap VM_MEM_NOT_CACHEABLE）。
 * fail-closed：空指针/0 页/任何 1 页可缓存均返回 false；out_sample_attr 可空，回填首个样本属性
 * （若失败且因某页可缓存，则回填该可缓存页的属性），供 bring-up 一次性诊断日志打印。 */
typedef BOOL  (*SurfacePagesUncachedFn)(VOID *ctx, const UINT64 *pas, UINT32 count,
                                        UINT32 *out_sample_attr);

struct SurfaceOps {
    SurfaceLookupFn       lookup_surface;
    SurfaceReleaseFn      release_surface;
    SurfaceLockFn         device_lock;
    SurfaceLockFn         device_unlock;
    SurfaceGetMemDescFn   get_mem_desc;
    SurfaceMapMemDescFn   map_mem_desc;
    SurfaceUnmapMemDescFn unmap_mem_desc;
    SurfaceQueryGeometryFn query_geometry;
    SurfaceCacheCleanFn   cache_clean;   /* 可空 */
    VOID                 *ctx;

    /* ---- v152：零拷贝路径的两个可选回调（追加在末尾，均为 nullptr 时整体回退 memcpy） ----
     * 放在 ctx 之后而不是中间，是为了让现有所有"逐字段赋值"的 host mock 表继续按
     * 原顺序初始化；新字段不参与 Init() 的 8 条必需检查。
     *
     * get_phys_pages  —— 抽 IOSurface 的 4 KB 物理页（内核侧走
     *                    IOMemoryDescriptor::getPhysicalSegment，与 Iris2Device 的
     *                    pageable SG 分配同一条已验证写法）；
     * cache_inv_clean —— 首次把 IOSurface 交给 IRIS2 DMA **之前**的 `dc civac + dsb sy`
     *                    （clean & invalidate：清掉"初始零页"的脏行，避免日后回写覆盖
     *                    IRIS2 刚解出来的帧）。注意它和 cache_clean 不是一回事：
     *                    cache_clean 仍是 `dc cvac`（Clean to PoC），只做单向刷出。 */
    SurfaceGetPhysPagesFn get_phys_pages;   /* 可空 */
    SurfaceCacheCleanFn   cache_inv_clean;  /* 可空；同一签名，语义 = dc civac */

    /* ---- v153：pmap 非可缓存页探测（追加在末尾；nullptr = fail-closed 按可缓存处理） ---- */
    SurfacePagesUncachedFn pages_uncached;  /* 可空 */
};

/* ------------------------------------------------------------------ *
 * 4. SurfaceBridge —— 取得/释放/标脏，失败时逐层回退，零泄漏
 * ------------------------------------------------------------------ */
class SurfaceBridge {
public:
    SurfaceBridge() = default;

    /* 绑定 ops。表里 8 个必需回调任一为空 ⇒ kSurfaceErrInvalidArg。 */
    INT32 Init(const SurfaceOps *ops);
    BOOL  IsReady() const { return inited_; }

    /* lookup → lock(0) → get_mem_desc → map_mem_desc → query_geometry → unlock(0)。
     * 任一步失败：按相反顺序回退（unlock / unmap / release），*out 归零、valid = false。 */
    INT32 MapById(UINT32 surface_id, VOID *task, MappedSurface *out);

    /* 标脏/发布：lock(0) + unlock(0)。这是递增 seed 的唯一安全方式
     * （绝不裸写 surface+0x9c）。s 为空 / 未 valid / 无 surface ⇒ 拒绝。 */
    INT32 MarkDirty(MappedSurface *s);

    /* 解映射：unmap(mem_map, mem_desc) → release(surface) → 归零。可重复调用。 */
    VOID Unmap(MappedSurface *s);

    /* v152：把 s 的 IOSurface 内存对象摊平成 4 KB 物理页表。
     * 未 Init / s 无效 / 无 mem_desc / 参数空 / ops 表没装 get_phys_pages ⇒ 负值，
     * 调用方据此整体回退 memcpy（**绝不**拿半个页表去建 SMMU 映射）。 */
    INT32 ExtractPhysPages(const MappedSurface *s, UINT64 *out_pas, UINT32 cap_pages,
                           UINT32 *out_count) const;

    /* v152：clean & invalidate 一段 CPU 虚拟地址（内核侧 `dc civac` + `dsb sy`）。
     * ops 表没装 cache_inv_clean（host mock / 老表）时是**安全 no-op**，不崩不报错。 */
    VOID InvalidateCleanRange(VOID *va, UINT32 len) const;

    /* v153：判定一段物理页表是否全页非可缓存（fail-closed：未 Init / 未装回调 / 空表 /
     * 任一页可缓存 ⇒ false）。调用方仅在返回 true 且门禁开启时跳过 InvalidateCleanRange。 */
    BOOL PagesAreUncached(const UINT64 *pas, UINT32 count, UINT32 *out_sample_attr) const;

private:
    const SurfaceOps *ops_ = nullptr;
    BOOL              inited_ = false;
};

/* ------------------------------------------------------------------ *
 * 5. NV12 线性拷贝：IRIS2 (Y/UV 512 对齐) → IOSurface (小 bpr，逐行)
 * ------------------------------------------------------------------ *
 * 源布局（core/Iris2BufferCalc.h §1）：Y 在 base+0，UV 在 base + y_stride*y_scanlines，
 * 两者 stride 都是 src_y_stride，每个 UV 行覆盖 width 字节（CbCr 交织）。
 *
 * 目标布局：
 *   plane_count >= 2：Y = va+planes[0].offset / bpr = planes[0].bytes_per_row，
 *                     UV = va+planes[1].offset / bpr = planes[1].bytes_per_row；
 *   plane_count <= 1（packed NV12 回退）：Y bpr = planes[0].bytes_per_row，
 *                     uv_offset = y_bpr * height，uv_bpr = y_bpr。
 *
 * 校验：width/height 都 >= 2 且为偶数；src_size 够 Y + UV；dst 两个 plane 的
 * `offset + (rows-1)*bpr + row_bytes` 都落在该 plane 的 alloc_size / surface size 内。
 * 拷贝完对 Y、UV 两个目标范围各调一次 cache_clean（非空时），顺序 Y → UV。
 *
 * v144：先走 ClassifySurfaceFormat() 的 O(1) 分派，不再"任何格式都当 NV12 试一遍"：
 *   kSurfaceCopyNv12BiPlanar -> 上面这套（含 plane_count <= 1 的 packed 回退）；
 *   kSurfaceCopyLumaOnly8    -> 'L008'：只拷 Y。copy_w/copy_h 由目标平面裁剪
 *                               （planes[0].width/height 为 0 时回退 dst->width/height，
 *                               实机 L008 就是 plane_count==0 + 顶层 w/h 的形状）；
 *                               不写 UV、不读源 UV 区，cache_clean 只清写过的 Y 范围；
 *   kSurfaceCopyP010BiPlanar -> kSurfaceErrUnsupportedFmt（'x420'/'xf20'，M3 槽位）；
 *   kSurfaceCopyUnsupported  -> kSurfaceErrUnsupportedFmt（真未知格式，不是 Bounds）。
 * 目标 plane 0 的 bytes_per_row == 0（1D raw-byte 码流 ring）仍在分派前按几何拒绝。
 */
INT32 CopyIris2Nv12ToSurface(const UINT8 *src_base, UINT32 src_size,
                             UINT32 src_y_stride, UINT32 src_y_scanlines,
                             UINT32 width, UINT32 height,
                             MappedSurface *dst,
                             SurfaceCacheCleanFn cache_clean, VOID *cache_ctx);

/* ------------------------------------------------------------------ *
 * 5b. v152：SMMU 黑洞页零拷贝几何规划器 + PA 页表拼装器（纯 freestanding）
 * ------------------------------------------------------------------ *
 * 目标：不再把 IRIS2 解出来的帧 memcpy 进 IOSurface，而是**把 IOSurface 本身**以
 * 4 KB 页粒度散映射进 SMMU（FTB 拿到的不再是"一整段物理连续内存"，而是一个 IOVA
 * 窗口，窗口内的页可以是任意 PA），让 IRIS2 直接 DMA 写进 IOSurface 的物理页。
 *
 * "黑洞页"：SMMU 的地址窗口必须按 IRIS2 的 NV12_128 布局（stride/scanlines 全按
 * 128/32/16 对齐）连续排布，而 IOSurface 的 Y/UV 两段在页表里极可能不是"刚好
 * 首尾相接"。缺口用**一个复用的哑页（dummy PA）**填满 —— IRIS2 往黑洞页里写没有
 * 任何语义（那几个字节永远不被读），只要它是个真实的、可写的、4 KB 对齐的页即可。
 *
 * 这里**不** include core/Iris2BufferCalc.h：services/ 要能单独编（host 单测 + 内核
 * 归档两种形态都不依赖 core 头）。NV12_128 的常数直接取自高通官方
 * msm_media_info.h:100-107（COLOR_FMT_NV12_128）：
 *     Y  stride 对齐 128    (MSM_MEDIA_ALIGN(width, 128))
 *     Y  scanlines 对齐 32  (MSM_MEDIA_ALIGN(height, 32))
 *     UV scanlines 对齐 16  (MSM_MEDIA_ALIGN(MSM_MEDIA_ALIGN(height, 2) / 2, 16))
 *     UV 起始 = Y stride * Y scanlines，UV 的 stride 与 Y 相同。
 */

enum : UINT32 {
    kZeroCopyPageBytes       = 4096u,  /* SMMU / XNU 页粒度（两边都不假设 16 KB） */
    kZeroCopyNv12StrideAlign = 128u,   /* msm_media_info.h: NV12_128 Y stride 对齐 */
    kZeroCopyNv12YScanAlign  = 32u,    /* msm_media_info.h: NV12_128 Y scanlines 对齐 */
    kZeroCopyNv12UvScanAlign = 16u,    /* msm_media_info.h: NV12_128 UV scanlines 对齐 */
    kZeroCopyMinDim          = 96u     /* 小于 96 的 coded 尺寸没有硬解路径，不规划 */
};

/* 一次零拷贝的完整几何：IRIS2 侧（NV12_128）与 IOSurface 侧（页拼装）的对账单。
 * 纯 POD，无构造函数（零静态构造器）。eligible == false 时其余字段全部为 0。 */
struct ZeroCopyPlan {
    BOOL   eligible;
    UINT32 iris_stride;         /* NV12_128 Y/UV 共用的 stride = AlignUp(coded_w, 128) */
    UINT32 iris_y_scanlines;    /* AlignUp(coded_h, 32) */
    UINT32 iris_uv_scanlines;   /* AlignUp((coded_h + 1) / 2, 16) */
    UINT32 iris_total_bytes;    /* AlignUp(iris_stride * (y_scan + uv_scan), 4096) */
    UINT32 y_start_page;        /* p0.offset / 4096 */
    UINT32 y_real_pages;        /* (p1.offset - p0.offset) / 4096：真 IOSurface 页 */
    UINT32 y_dummy_pages;       /* (iris_y_bytes - y_span) / 4096：黑洞页 */
    UINT32 uv_start_page;       /* p1.offset / 4096 */
    UINT32 uv_real_pages;       /* 可用的真 UV 页（不足则用黑洞页补齐） */
    UINT32 uv_dummy_pages;      /* need_uv_pages - uv_real_pages */
    UINT32 total_pages;         /* = y_real + y_dummy + uv_real + uv_dummy */
};

/* 规划一次零拷贝。安全红线（任一不满足 ⇒ *out 整体清零、返回 false、回退 memcpy）：
 *   1. dst 有效、plane_count >= 2，且 pixel_format 是 2-plane 8bit NV12（'420v'/'420f'，
 *      与 ClassifySurfaceFormat() 的分派结果一致；'L008'/'x420'/'xf20'/0 一律 false）；
 *   2. coded_w/coded_h 都 >= 96（再小的尺寸没有硬解路径）；
 *   3. 两个 plane 的 bytes_per_row **精确等于** NV12_128 的 stride —— 竖屏 1080x1920 的
 *      bpr=1088 对 stride=1152 在此自动回退；
 *   4. 两个 plane 的 offset 都 4 KB 对齐、p1 > p0、dst.size > p1；
 *   5. Y 段：y_span = p1-p0 必须 >= coded_h*stride（装得下可见行）、<= iris_y_bytes，
 *      且与 iris_y_bytes 的差额是整页；
 *   6. UV 段：dst.size - p1 装得下可见 UV 行；真 UV 页不够时用黑洞页补齐，且总页数
 *      至少覆盖 iris_total_bytes；所有页号 + 页数不得越过 surface 的总页数。
 * 注：`(iris_y_bytes - y_span)` 必然是 4096 的整数倍（stride 是 128 的倍数、y_scan 是
 * 32 的倍数 ⇒ stride*y_scan 恒为 4096 的倍数，两个 offset 也已页对齐），这一条是
 * 防御性检查，正常几何下不会触发。 */
BOOL PlanZeroCopyNv12_128(const MappedSurface &dst, UINT32 coded_w, UINT32 coded_h,
                          ZeroCopyPlan *out);

/* 按规划把"真页 + 黑洞页"拼成一张长度 = plan.total_pages 的 PA 表：
 *   [0 .. y_real-1]                    = surf_pas[y_start_page ...]
 *   [y_real .. y_real+y_dummy-1]       = dummy_pa
 *   [.. .. +uv_real-1]                 = surf_pas[uv_start_page ...]
 *   [.. .. +uv_dummy-1]                = dummy_pa
 * 校验：!plan.eligible / out_pas 或 out_count 为空 / dummy_pa 为 0 或非 4 KB 对齐 /
 *       out_cap < total_pages / total_pages 与四段之和不符 ⇒ kSurfaceErrInvalidArg；
 *       页号越界（y 或 uv）⇒ kSurfaceErrBounds；任何被引用的 surf_pas 为 0 或非 4 KB
 *       对齐 ⇒ kSurfaceErrInvalidArg。
 * **先全量校验、再落表**：失败时 out_pas 一个字节都不会被写，*out_count 归 0。 */
INT32 BuildZeroCopyPaTable(const ZeroCopyPlan &plan, const UINT64 *surf_pas,
                           UINT32 surf_page_count, UINT64 dummy_pa, UINT64 *out_pas,
                           UINT32 out_cap, UINT32 *out_count);

/* ------------------------------------------------------------------ *
 * 6. 核内传输适配器（host 测试不编译这一段）
 * ------------------------------------------------------------------ *
 * 核内日志是**注入式**的（AGENTS.md §3.1 禁止裸 kprintf，且本 worker 不改
 * common/DebugUtil/DebugTags.def）。调用方用自己模块的 TAG 转发一行即可；
 * 不注入则完全静默（仍然 fail-closed）。
 */
#if !defined(DAGU_VIDEO_HOST_TEST)
typedef VOID (*SurfaceLogFn)(const CHAR8 *line);

/* 绑定 IOSurfaceRoot + 13 条序言校验 + 填 ops。返回 true 才可 MapById。
 * 可重复调用；首次成功后缓存。 */
BOOL MakeKernelSurfaceOps(SurfaceOps *out);

/* 可选：装日志接收器（nullptr = 静默）。 */
VOID SetKernelSurfaceLog(SurfaceLogFn fn);
#endif /* !DAGU_VIDEO_HOST_TEST */

}  /* namespace dagu_video */

#endif /* DAGU_VIDEO_SURFACE_H */

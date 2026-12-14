/* AppleD5500Core.h —— `AppleD5500` UserClient 的纯 C++ 核（M2 Wave 2）
 *
 * 目标：把 21H461 kext `AppleD5500UserClient` 的 8 条 selector、状态机、
 * ring/记录几何、AVCC/HVCC→Annex-B 转换、NV12 拷贝全部收敛到一个
 * **host 可单测、零 IOKit 依赖** 的类里；真正的硬件与 IOSurface 传输
 * 通过两张函数指针表注入（D5500BackendOps + SurfaceBridge）。
 *
 * 契约来源（逐条可复核）：
 *   - include/AppleD5500Abi.h              —— 8 条 selector 的字节布局/错误码/状态机
 *   - _work/modules/video/m2-apple-d5500-spec.md §2.1-§2.6
 *                                          —— ring 大小公式、0x410 记录几何、sel5/sel6 语义
 *   - services/DaguVideoSurface.h           —— IOSurface 映射/标脏/NV12 逐行拷贝
 *   - codec/AnnexBConverter.h               —— avcC/hvcC 解析与帧转换
 *
 * 编码约束（AGENTS.md §3.1）：只依赖 package/common/types.h 的宽度类型；
 * 无 STL、无异常、无 RTTI、无静态构造器（全类 POD + 平凡默认构造）。
 *
 * ── ring 几何（本文件实现的唯一公式，逐字来自 spec §1.2）───────────────
 *   ringSize(codec,w,h) =
 *     H.264 : 3*w*h
 *     HEVC  : p = w*h; p < 0x1FA400 ? 4*p : (2*p & ~3); 再截断到 0x100000
 *   用户态分配：IOSurfaceAllocSize = page_align(ringSize + 0x10000)
 *   完成记录 n：ringBase + ringSize + 0x410*n，n = frameIndex % 记录槽数
 *   （v151：槽数 = min(63, (surfaceSize - ringSize) / 0x410)，真机 0x10000 尾部
 *   恒为 63；**63 不是 2 的幂**，不许再用 & (count-1)）。
 *   ⇒ 记录区固定预留 0x10000 B，**不是** ringSize = surfaceSize - 0x4100。
 *   surface 尺寸比公式值大（page 对齐）时以公式值为准；公式值 + 0x10000
 *   装不下时才回退到 surfaceSize - 0x10000（见 HandleCreateDecodeDevice）。
 */
#ifndef DAGU_APPLE_D5500_CORE_H
#define DAGU_APPLE_D5500_CORE_H

#include "types.h"

#include "AppleD5500Abi.h"
#include "AnnexBConverter.h"
#include "DaguVideoSurface.h"
/* v144：sel0 必须从 ring 里的第一个 SPS 解出真实几何/chroma/位深，再按能力表准入。
 * 两个头都只有 POD / inline / 函数声明，不引入任何静态构造器。 */
#include "SpsParser.h"
#include "VideoCodecCaps.h"

namespace dagu_video {

/* ------------------------------------------------------------------ *
 * 0. 返回码
 * ------------------------------------------------------------------ *
 * kD5500Ok / 0x134 / 0x136 / 0x138 是 ABI 里**实证**的取值：
 *   - 0x134/0x136/0x138 由 kext 的 externalMethod 直接返回（不是 IOReturn 空间）；
 *   - 其余是 IOReturn（0xE00002xx），按 spec §2.1 越态一律 kIOReturnNotReady。
 * 下面的负常量就是对应 IOReturn 的 32 位补码，测试用 static_cast<UINT32>
 * 与 0xE00002CD 等逐位比对（ReturnCodeU32）。
 */
enum D5500Return : INT32 {
    kD5500Ok                    = 0,
    kD5500ErrInvalidArg        = -536870206,  /* 0xE00002C2 kIOReturnBadArgument    */
    kD5500ErrError             = -536870212,  /* 0xE00002BC kIOReturnError          */
    kD5500ErrNoMemory          = -536870211,  /* 0xE00002BD kIOReturnNoMemory       */
    kD5500ErrNoSpace           = -536870207,  /* 0xE00002C1 kIOReturnNoSpace        */
    kD5500ErrNotReady          = -536870195,  /* 0xE00002CD kIOReturnNotReady       */
    /* v152：零拷贝规划器拒绝这块表面（几何不兼容 / 页数超上限）。
     * 0xE00002C7 = kIOReturnUnsupported。核只检查"非 0"，具体值只进日志。 */
    kD5500ErrUnsupported       = -536870201,

    /* ABI 码（kext 原样返回，host 测试逐条断言） */
    kD5500AbiInvalidSlot       = 0x134,
    kD5500AbiUnsupportedDrm    = 0x136,
    kD5500AbiNoDecoder         = 0x138,

    /* 本实现内部诊断码：**不在** 21H461 的码域里，只写进 DecodeFrameOut.error，
     * 不做成 externalMethod 的返回值，避免与 ABI 码混淆。 */
    kD5500CoreErrBitstream     = 0x139,  /* AVCC/HVCC→Annex-B 转换失败 */
    kD5500CoreErrBackend       = 0x13A,  /* backend_.decode_frame 失败 */
    kD5500CoreErrCopy          = 0x13B,  /* IRIS2 NV12 → IOSurface 拷贝失败 */
    kD5500CoreErrScratch       = 0x13C   /* 暂存区不可用（未注入 alloc_scratch） */
};

/* v152：零拷贝快路径的"尺寸不匹配"信号。数值与 core/Iris2SessionRunner.h 的
 * kRunnerErrSizeMismatch 完全一致（-48），但本头不能 include runner 头（services/ 要能单独
 * host 编译），所以在这里独立定义一份；services/AppleD5500.cpp 的 thunk 把它逐值直传，
 * 核收到它之后解掉这块表面的 SMMU 映射并当帧回退 memcpy。 */
constexpr INT32 kD5500ErrSizeMismatch = -48;

/* 把返回码还原成 32 位无符号视图（测试与日志用；不改变返回值语义）。 */
static inline UINT32 ReturnCodeU32(INT32 rc) { return static_cast<UINT32>(rc); }

/* ------------------------------------------------------------------ *
 * 1. ring / 记录 / 参数集几何常量
 * ------------------------------------------------------------------ */
enum : UINT32 {
    /* spec §1.2：用户态 IOSurface 多分配 0x10000 B 给 0x410 记录环
     * （63 × 0x410 = 0xFFF0 ≤ 0x10000；64 槽需要 0x10100，装不下）。
     * v151：真机 21H461 `H264H8.videodecoder` @0x20187fc48 用
     * `smaddl x1, w28, #0x410, x8` 按 args[2] 现读记录（**无掩码**），
     * 因此 64 KiB 尾部要尽量用满，环深从 16 提到 63。 */
    kD5500RingRecordReserve = 0x10000u,
    /* 采纳用户态 in->ringSize 的最低记录槽数（历史 v141 的 16 槽）。
     * 只要尾部还有 16 槽就采纳；实际槽数按尾部长动态取，绝不越界。 */
    kD5500MinRecordCount    = 16u,
    /* sel0 缓存参数集（Annex-B）缓冲区 */
    kD5500ParamSetCap       = 4096u,
    /* HEVC ring 公式阈值/上限（spec §1.2 逐字） */
    kD5500HevcRingThreshold = 0x1FA400u,
    kD5500HevcRingCap       = 0x100000u,
    /* NAL 长度前缀默认宽度（spec §2.3：0 时回退 4） */
    kD5500NalLenDefault     = 4u,
    /* 暂存区增长粒度：避免每帧 realloc */
    kD5500ScratchGrow       = 0x10000u
};

/* ------------------------------------------------------------------ *
 * 2. 后端注入表
 * ------------------------------------------------------------------ */

/* 一次解码输出（IRIS2 线性 NV12：Y 在 va+0，UV 在 va + y_stride*y_scanlines）。 */
struct DecodedNv12View {
    const UINT8 *va;
    UINT32       size;
    UINT32       y_stride;
    UINT32       y_scanlines;
    UINT32       width;
    UINT32       height;
    UINT32       cookie;      /* backend 自己的句柄，release_frame 原样收回 */
};

/* v143：一帧的逐阶段微秒分解（POD，平凡构造，零静态构造器）。
 *
 * 只有在 D5500BackendOps::now_us 非空时才会被写入；now_us 为空时整段采样被跳过，
 * perf_ 恒为 0（既然后端没给时钟，就不该假装量到了 0 us）。`frames` 只统计**完成**的帧，
 * `errors` 是 t0 之后失败的帧（转换/后端/拷贝），两者都只在该时钟存在时计数。
 * 字段顺序就是 host 测试与 `video.perf` 的断言对象，不要重排。 */
struct D5500PerfSnapshot {
    UINT32 frames;
    UINT32 errors;
    UINT64 annexb_us_sum;
    UINT32 annexb_us_max;
    UINT64 decode_us_sum;
    UINT32 decode_us_max;
    UINT64 copy_us_sum;
    UINT32 copy_us_max;
    UINT64 dirty_us_sum;
    UINT32 dirty_us_max;
    UINT64 total_us_sum;
    UINT32 total_us_max;
    /* 最近一帧的分解（微秒）；frames == 0 时保持 0。 */
    UINT32 last_annexb_us;
    UINT32 last_decode_us;
    UINT32 last_copy_us;
    UINT32 last_dirty_us;
    UINT32 last_total_us;
    /* v153：零拷贝按需 SMMU 映射耗时（从 decode_us 里拆出，仅发生 map_surface_iova 的帧计数；
     * 稳态零拷贝与经典拷贝路径不增加任何时钟采样）。 */
    UINT32 map_count;
    UINT64 map_us_sum;
    UINT32 map_us_max;
    UINT32 last_map_us;
};

/* 硬件/内核侧注入表。除 alloc_scratch/free_scratch、cache_clean、log 外全部必需。
 * ctx 会作为第一个实参传给每个回调（与 ops.ctx 同值）。
 *
 * notify_async 对应 kext 的 sendAsyncResult64(ref, 0, {frame, status, rec_slot, 0, 0, 0}, 6)
 * （spec §2.7 & kext 0x6365350）：成功帧 status = 0；v151 起失败帧 status = 记录里的
 * error 码（0x139/0x13A/0x13B），slot = frameIndex % record_count_（0x410 记录槽下标，
 * 真机 63 槽；21H461 0x20187fc48 对 args[2] 无掩码）。 */
struct D5500BackendOps {
    VOID  *ctx;

    INT32 (*open_session)(VOID *ctx, UINT32 codec_type, UINT32 width, UINT32 height,
                          UINT32 *out_session_id);
    INT32 (*decode_frame)(VOID *ctx, const UINT8 *annexb, UINT32 annexb_len,
                          UINT32 frame_index, DecodedNv12View *out_frame);
    VOID  (*release_frame)(VOID *ctx, UINT32 cookie);
    INT32 (*flush)(VOID *ctx);
    VOID  (*close_session)(VOID *ctx);
    VOID  (*notify_async)(VOID *ctx, UINT64 frame_number, UINT64 status, UINT64 slot);

    /* 可选：0x410 记录写完与 NV12 拷贝后的 dc civac + dsb sy。
     * 签名与 SurfaceCacheCleanFn 完全一致，可直接透传给 CopyIris2Nv12ToSurface。 */
    VOID  (*cache_clean)(VOID *ctx, VOID *va, UINT32 len);

    /* 可选：暂存区（Annex-B 输出）。kernel 侧用 IOMalloc/IOFree，host 侧用 malloc/free。
     * 两个要么都给、要么都不给（Init 校验）。调用方也可在 Init 里直接给 buffer。 */
    UINT8 *(*alloc_scratch)(VOID *ctx, UINT32 bytes);
    VOID  (*free_scratch)(VOID *ctx, UINT8 *ptr, UINT32 bytes);

    /* 可选：日志（一行，不带换行）。0 = 静默。 */
    VOID  (*log)(VOID *ctx, const CHAR8 *msg);

    /* 可选（v143）：单调微秒时钟。nullptr ⇒ 逐帧 perf 采样整段跳过，perf_ 恒 0，
     * 所有既有后端（含 host 测试）的行为逐字节不变。 */
    UINT64 (*now_us)(VOID *ctx);

    /* 可选（v143）：每完成一帧后的微秒分解，顺序与 D5500PerfSnapshot.last_* 一致。
     * AppleD5500.cpp 用它跨 session 累计全局统计并按预算打日志；nullptr 时只更新本
     * session 的快照。 */
    VOID (*on_frame_perf)(VOID *ctx, UINT32 frame_index, UINT32 annexb_us, UINT32 decode_us,
                          UINT32 copy_us, UINT32 dirty_us, UINT32 total_us);

    /* ---- v152：零拷贝 NV12 的三个可选钩子（追加在末尾，全部可为 nullptr）---------------
     * 三个要么都给、要么都不给：核里只要缺一个就整体走经典 memcpy 路径，既有 mock 表
     * （tests/test_apple_d5500.cpp 的零初始化 D5500BackendOps）因此逐字节不受影响。
     *
     *   map_surface_iova  把一块 IOSurface 的 4 KB 物理页按 NV12_128 布局拼成一张 PA 表，
     *                     散映射进 SMMU，返回一个连续的 IOVA 窗口。
     *                     *out_iova、*out_pages、*out_bytes 只在返回 kD5500Ok 时有效；
     *                     失败（几何不兼容、无哑页、无内存）⇒ 该表面本 session 不再重试。
     *   unmap_surface_iova 释放那个 IOVA 窗口。**必须在 IOSurface 解映射/释放之前调用**：
     *                     窗口还在时把 surface 的物理页还给系统，等于让 IRIS2 继续 DMA
     *                     进别人的页。
     *   decode_frame_external 一帧直接解码进 ext_iova（ext_size 是 IOVA 字节数），
     *                     返回 kD5500Ok / kD5500ErrSizeMismatch / 其它负错误码。
     */
    INT32 (*map_surface_iova)(VOID *ctx, const MappedSurface *s, UINT32 coded_w, UINT32 coded_h,
                              UINT32 *out_iova, UINT32 *out_pages, UINT32 *out_bytes);
    VOID  (*unmap_surface_iova)(VOID *ctx, UINT32 iova, UINT32 pages);
    INT32 (*decode_frame_external)(VOID *ctx, const UINT8 *annexb, UINT32 annexb_len,
                                   UINT32 frame_index, UINT32 ext_iova, UINT32 ext_size,
                                   UINT32 *out_w, UINT32 *out_h);
};

/* ------------------------------------------------------------------ *
 * 3. AppleD5500Session —— 一个 UserClient 的全部状态
 * ------------------------------------------------------------------ *
 * 平凡默认构造（无用户提供构造函数 / 无虚函数 / 无成员初始化器），因此
 * 全局实例落在 BSS，**零静态构造器**；也能安全地整块清零。
 */
class AppleD5500Session {
public:
    /* 尺寸为 kMaxPoolSlots 的槽表 + ring surface + 参数集缓存；实测 ~19 KiB。 */
    INT32 Init(SurfaceBridge *bridge, const D5500BackendOps &ops,
               UINT8 *scratch, UINT32 scratch_cap);

    /* ---- 8 条 selector ---- */
    INT32 HandleCreateDecodeDevice(const d5500::CreateDecodeDeviceIn *in, UINT32 in_size,
                                   d5500::CreateDecodeDeviceOut *out, UINT32 out_size,
                                   VOID *client_task);
    INT32 HandleDestroyDecodeDevice(const d5500::DestroyDecodeDeviceIn *in, UINT32 in_size,
                                    d5500::DestroyDecodeDeviceOut *out, UINT32 out_size);
    INT32 HandleDecodeFrame(const d5500::DecodeFrameIn *in, UINT32 in_size,
                            d5500::DecodeFrameOut *out, UINT32 out_size);
    INT32 HandleMapPixelBuffer(const d5500::MapPixelBufferIn *in, UINT32 in_size,
                               d5500::MapPixelBufferOut *out, UINT32 out_size,
                               VOID *client_task);
    INT32 HandleUnmapPixelBuffer(const d5500::UnmapPixelBufferIn *in, UINT32 in_size,
                                 d5500::UnmapPixelBufferOut *out, UINT32 out_size);
    /* sel5：ABI 线上格式是 SetCryptSession（in 0x18 / out 0x4）。明文播放的
     * 用户态只写不读，故本核只缓存字段并回 0。 */
    INT32 HandleSetCryptSession(const d5500::SetCryptSessionIn *in, UINT32 in_size,
                                d5500::SetCryptSessionOut *out, UINT32 out_size);
    /* 同一条 sel5 的显式 flush 变体（布局相同）；调用 backend_.flush()。
     * 仅诊断/测试用；Dispatch(5) 走 HandleSetCryptSession（ABI 语义）。 */
    INT32 HandleFlush(const d5500::SetCryptSessionIn *in, UINT32 in_size,
                      d5500::SetCryptSessionOut *out, UINT32 out_size);
    INT32 HandleGetSessionId(const d5500::GetSessionIdIn *in, UINT32 in_size,
                             d5500::GetSessionIdOut *out, UINT32 out_size);
    INT32 HandleSetCallback(const d5500::SetCallbackIn *in, UINT32 in_size,
                            d5500::SetCallbackOut *out, UINT32 out_size);

    /* selector 派发（0..7）。in/out 按 ABI 尺寸逐个校验。 */
    INT32 Dispatch(UINT32 selector, const VOID *in, UINT32 in_size,
                   VOID *out, UINT32 out_size, VOID *client_task);

    /* 任意状态可调、可重复调用：解映射全部活槽 + ring，关后端会话，释放暂存区。 */
    VOID Teardown();

    /* ---- ring 几何（public：UserClient / 测试 / 文档共用同一份公式） ---- */
    static UINT32 ComputeRingSize(UINT32 codec_type, UINT32 width, UINT32 height);
    /* 偏移 = ring_size_ + 0x410*(frame_index % record_count())；
     * record_count() 真机恒 63（尾部 0x10000 / 0x410 = 63）。 */
    UINT32 RingRecordOffset(UINT32 frame_index) const;

    /* ---- 诊断 ---- */
    d5500::D5500ClientState state() const { return state_; }
    UINT32 session_id() const { return session_id_; }
    UINT32 ring_size() const { return ring_size_; }
    /* v151：本 session 实际使用的 0x410 记录槽数（1..63），由 sel0/sel2 按
     * (ring_surface_.size - ring_size_) / 0x410 动态取，上限 kRingRecordCount。 */
    UINT32 record_count() const { return record_count_; }
    UINT32 ring_surface_size() const { return ring_surface_.size; }
    /* v153：供后端在首次 open 时一次性探测 ring surface 的 pmap 缓存属性（只读）。 */
    const MappedSurface &ring_surface() const { return ring_surface_; }
    UINT32 frames_decoded() const { return frames_decoded_; }
    UINT32 decode_errors() const { return decode_errors_; }
    UINT32 active_pool_count() const { return active_pool_count_; }
    UINT32 param_sets_len() const { return param_sets_len_; }
    UINT8  nal_length_size() const { return nal_len_size_; }
    BOOL   is_hevc() const { return is_hevc_; }
    BOOL   pool_slot_mapped(UINT32 slot) const;
    /* v142：把某个已映射槽的真实 surface 几何读回来（sel3 telemetry 用）。
     * 只读；越界槽或未映射槽一律 nullptr（调用方不需要另设同步：槽表只被
     * sel3/sel4 在客户端锁内改写，日志侧读到的要么是旧值要么是新值）。 */
    const MappedSurface *pool_slot(UINT32 slot) const {
        return (slot < d5500::kMaxPoolSlots && pool_[slot].valid) ? &pool_[slot] : nullptr;
    }
    UINT32 width() const { return width_; }
    UINT32 height() const { return height_; }
    UINT32 codec_type() const { return codec_type_; }
    UINT32 record_writes() const { return record_writes_; }
    UINT64 callback() const { return callback_; }
    UINT64 callback_refcon() const { return callback_refcon_; }
    /* v143：逐阶段微秒 trace 的本 session 快照（now_us 为空时恒 0）。 */
    const D5500PerfSnapshot &perf() const { return perf_; }
    /* v144：sel0 从 ring 里解出的 SPS（未准入/解析失败时 valid == false）。
     * 只读；日志与诊断用它，不参与任何选择器判定。 */
    const ParsedSps &sps() const { return sps_; }

private:
    /* 内部工具（无外部链接，避免头文件里堆实现细节） */
    VOID   Reset();
    VOID   ZeroBytes(VOID *p, UINTN n);
    VOID   CopyBytes(UINT8 *dst, const UINT8 *src, UINTN n);
    VOID   Log(const CHAR8 *msg);
    INT32  EnsureScratch(UINT32 need);
    VOID   ReleaseScratch();
    INT32  BuildParamSets(const UINT8 *rec, UINT32 len, BOOL is_hevc);
    INT32  BuildParamSetsFromAnnexB(const UINT8 *data, UINT32 len);
    /* Format C：裸 [len][NAL]... 序列（无 avcC/hvcC 封装时的兜底）。 */
    INT32  BuildParamSetsFromLengthPrefixed(const UINT8 *rec, UINT32 len);
    BOOL   AppendParamSet(const UINT8 *payload, UINT32 len, UINT32 *out_off);
    VOID   LogParamSetsHex(const UINT8 *rec, UINT32 len);
    VOID   LogRingGeometry(UINT32 ring_id, UINT32 surf_size, UINT32 ring_size,
                           UINT32 codec, UINT32 init_bytes, UINT32 nal_len);
    /* v144：sel0 的 SPS 解析/准入诊断行。三行都用本文件里 freestanding 的
     * AppendText/AppendU32/AppendI32 拼串（零 printf、零 STL）。 */
    VOID   LogSpsParseFailed(UINT32 codec, UINT32 len);
    VOID   LogSpsRejected(UINT32 codec, INT32 admit, const ParsedSps &sps);
    VOID   LogSpsAccepted(UINT32 codec, const ParsedSps &sps);
    /* v144：sel0 的唯一失败收口 —— 解 ring 映射、清 params_/sps_/ring_size_（并把
     * ring_surface_ 归零，等价于 ring_mapped_ = false），状态保持 kCallbackSet，
     * 绝不进 kDeviceCreated，然后原样返回传入的 ABI 码。 */
    INT32  FailCreateDecodeDevice(INT32 rc);
    /* v152：释放一个池槽的零拷贝 SMMU 窗口（先于 bridge_->Unmap，见 .cpp）。 */
    VOID   UnmapPoolSlotSmmu(UINT32 slot);
    VOID   UnmapAllPoolSlots();
    VOID   CloseBackendSession();
    VOID   FillDecodeRecord(d5500::DecodeFrameOut *out,
                            const d5500::DecodeFrameIn *in);
    /* v151：记录槽号 = frame_index % record_count_（63 非 2 的幂，禁止位掩码）。 */
    UINT32 RecordSlotFor(UINT32 frame_index) const;
    /* 把 out 的 0x410 字节镜像到 ring 尾部对应槽；越界/未映射返回 false。 */
    BOOL   MirrorDecodeRecord(const d5500::DecodeFrameOut *out, UINT32 frame_index);
    /* v151：三条内部失败路径的唯一收口 —— 回显 + 写带 error 的 0x410 记录 +
     * notify_async(status = err_code, slot = rec_slot)；仍然 return kD5500Ok。
     * 客户端 AppleD5500DecodeFrameResponse 靠记录里的 error/pixelBufferCount/
     * ringOffset 释放该帧的像素缓冲与 ring 槽，并按 args[2] 重放记录，缺一条就
     * 会把 lastFrameEmitted 卡死（8/9 号 4K30 现场的真实故障模式）。 */
    VOID   EmitDecodeErrorRecord(d5500::DecodeFrameOut *out,
                                 const d5500::DecodeFrameIn *in, UINT32 err_code);
    /* v143：采样一次后端时钟（nullptr ⇒ 0），以及一帧完成后的快照 + 回调更新。 */
    UINT64 NowUs();
    VOID   RecordFramePerf(UINT32 frame_index, UINT64 t0, UINT64 t1, UINT64 t_dec_start,
                           UINT64 t2, UINT64 t3, UINT64 t4, BOOL did_map);

    SurfaceBridge        *bridge_;
    D5500BackendOps       backend_;
    d5500::D5500ClientState state_;
    BOOL                  inited_;
    BOOL                  session_open_;

    UINT32                session_id_;
    UINT32                width_;
    UINT32                height_;
    /* v152：sel0 从 SPS 解出的**未裁剪** coded 几何。open_session 用它开会话（9 号机
     * 4K HEVC 的 coded_height 是 2176，显示高度 2160），对外 out / SPS 字段仍报显示尺寸。
     * Reset()/Teardown() 清零；零拷贝规划也用这一对尺寸（NV12_128 按 coded 对齐）。 */
    UINT32                coded_width_;
    UINT32                coded_height_;
    UINT32                codec_type_;
    BOOL                  is_hevc_;
    UINT8                 nal_len_size_;
    UINT32                ring_size_;
    UINT32                record_count_;

    MappedSurface         pool_[d5500::kMaxPoolSlots];
    MappedSurface         ring_surface_;

    UINT8                 param_sets_[kD5500ParamSetCap];
    UINT32                param_sets_len_;
    annexb::ParamSets     params_;
    /* v144：sel0 解析结果（ParsedSps 是纯 POD，~96 B；Reset()/Teardown() 都整块清零）。 */
    ParsedSps             sps_;

    UINT8                *caller_scratch_;
    UINT32                caller_scratch_cap_;
    UINT8                *owned_scratch_;
    UINT32                owned_scratch_cap_;
    UINT8                *scratch_;
    UINT32                scratch_cap_;

    UINT64                callback_;
    UINT64                callback_refcon_;

    UINT32                frames_decoded_;
    UINT32                decode_errors_;
    UINT32                active_pool_count_;
    UINT32                record_writes_;
    D5500PerfSnapshot     perf_;
};

/* ------------------------------------------------------------------ *
 * 4. sel0 plain-struct 校验（header 已 static_assert；这里再做运行期自检）
 * ------------------------------------------------------------------ */
static inline BOOL D5500CoreAbiIsConsistent()
{
    return d5500::AbiTableMatchesStructs();
}

} /* namespace dagu_video */

#endif /* DAGU_APPLE_D5500_CORE_H */
